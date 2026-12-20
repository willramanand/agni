#include "sema/passes/ConformanceDeclarations.hpp"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/QualifiedMember.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/MemberLookup.hpp"
#include "sema/passes/DeclarationRecovery.hpp"
#include "sema/passes/MarkerDeclarations.hpp"
#include "sema/types/Aliases.hpp"
#include "source/SourceFile.hpp"

namespace Agni {

// IS1 A8 (D727, user 2026-11-22): one spelling for a generic owner's members,
// the owner's params implicit (`fn Holder.I<A>.m`, D476); written args are no
// specialization (D725).
SemaBailKind RejectExplicitOwnerArgs(Program& program, Unit& unit) {
  for (const auto& written : unit.m_Module.m_ExplicitOwnerArgs) {
    // The owner's declaration read in its module's own lists (an imported
    // module's types may not be registered yet while this unit declares).
    std::string dotted =
        written.m_Owner;  // `q::Holder` -> `q.Holder` (FindModuleMember)
    for (auto at = dotted.find("::"); at != std::string::npos;
         at = dotted.find("::", at)) {
      dotted.replace(at, 2, ".");
    }
    const Module* home = &unit.m_Module;
    std::string local = dotted;
    if (auto member = FindModuleMember(program, unit, dotted)) {
      home = member->first;
      local = member->second;
    }
    const std::vector<GenericParam>* generics = nullptr;
    const char* keyword = "enum ";
    for (const auto& st : home->m_Structures) {
      if (st.m_Name == local && !st.m_Generics.empty()) {
        generics = &st.m_Generics;
        keyword = "struct ";
      }
    }
    for (const auto& en : home->m_Enumerations) {
      if (en.m_Name == local && !en.m_Generics.empty()) {
        generics = &en.m_Generics;
      }
    }
    // D1071: `fn List<T>.clear` on `struct List<linear T>` re-spells the params
    // without `linear` to narrow the member (merge_owner_bounds); only that
    // owner accepts it.
    if (generics && !written.m_Respell.empty() &&
        written.m_Respell.size() == generics->size() &&
        std::ranges::any_of(*generics,
                            [](const auto& g) { return g.m_Linear; }) &&
        std::ranges::equal(
            written.m_Respell, *generics,
            [](const auto& n, const auto& g) { return n == g.m_Name; })) {
      continue;
    }
    // A generic alias owner (`type Twin<T> = Holder<T>`) names its own params;
    // members on it never get those params (hardening-debt), so the suggestion
    // names the target.
    std::string suggestion = written.m_Suggestion;
    for (const auto& al : home->m_Aliases) {
      if (al.m_Name == local && !al.m_Generics.empty()) {
        generics = &al.m_Generics;
        keyword = "type ";
        const size_t head = suggestion.find(' ') + 1;  // after `fn ` / `type `
        if (al.m_Target.m_Form == Type::Form::Named && head != 0 &&
            suggestion.compare(head, written.m_Owner.size(), written.m_Owner) ==
                0) {
          std::string target = al.m_Target.m_Name;
          for (auto at = target.find('.'); at != std::string::npos;
               at = target.find('.', at + 2)) {
            target.replace(at, 1, "::");
          }
          const auto qualifier = written.m_Owner.rfind("::");
          if (target.find("::") == std::string::npos &&
              qualifier != std::string::npos) {
            target.insert(0, written.m_Owner, 0, qualifier + 2);
          }
          suggestion.replace(head, written.m_Owner.size(), target);
        }
      }
    }
    std::string message;
    if (generics) {
      std::string params;
      for (const auto& g : *generics) {
        params += (params.empty() ? "" : ", ") + g.m_Name;
      }
      message = "parameters come from `" + std::string(keyword) +
                written.m_Owner + '<' + params + ">`; write `";
      message += suggestion;
      message += '`';
    } else {
      message = "`" + written.m_Owner + "` takes no parameters here; write `" +
                written.m_Suggestion + '`';
    }
    return FailNonThrowing(*unit.m_Source, "E0419", message, written.m_Span);
  }
  return SemaBailKind::None;
}
void BindConformanceStatements(Program& program, Unit& unit,
                               DeclarationRecovery& recovery) {
  auto& module = unit.m_Module;
  auto& source = *unit.m_Source;
  const auto local_type = [&](const std::string& name) {
    return std::ranges::any_of(module.m_Structures,
                               [&](const auto& s) { return s.m_Name == name; }) ||
           std::ranges::any_of(module.m_Enumerations,
                               [&](const auto& e) { return e.m_Name == name; });
  };
  // (target spelling, statement record index) of each checked statement; failed
  // targets.
  std::vector<std::pair<std::string, size_t>> made;
  std::set<std::string> failed;
  for (auto& decl : module.m_Conformances) {
    if (!decl.m_Statement) {
      continue;
    }
    const std::string target = decl.m_Target.m_Name.Str();
    if (decl.m_StatementRecord) {
      made.emplace_back(target, *decl.m_StatementRecord);
      continue;
    }
    recovery.Check(source, decl, [&]() -> SemaBailKind {
      const std::string path = decl.m_InterfaceType.m_Name;
      if (decl.m_Negated || IsMarkerOverride(unit, decl)) {
        return SemaBailKind::None;  // H4.1 / LC3 / LC6: capability override or opt-out
      }
      if (path == "Plain" &&
          !FindWrittenInterface(program, unit, decl.m_InterfaceType)) {
        // D575: the same refusal as the list form, before placement rules.
        return FailNonThrowing(
            source, "E0832",
            "'Plain' is inferred from the type's layout and cannot be "
            "implemented",
            decl.m_InterfaceSpan);
      }
      // is1-a7 review: hints print the interface with its args (`Mul<f32>`).
      const std::string written = QualifierText(decl.m_InterfaceType);
      // The list form of a local type: `struct Holder<T> impl I { .. }` (D702).
      const auto list_form = [&](const std::string& name) {
        const std::vector<GenericParam>* generics = nullptr;
        std::string text = "struct ";
        for (const auto& s : module.m_Structures) {
          if (s.m_Name == name) {
            generics = &s.m_Generics;
          }
        }
        for (const auto& en : module.m_Enumerations) {
          if (en.m_Name == name) {
            generics = &en.m_Generics;
            text = "enum ";
          }
        }
        text += name;
        if (generics && !generics->empty()) {
          for (size_t i = 0; i < generics->size(); ++i) {
            text += (i ? ", " : "<") + (*generics)[i].m_Name;
          }
          text += '>';
        }
        text += " impl ";
        text += written;
        text += " { .. }";
        return text;
      };
      if (decl.m_Target.m_Form == Type::Form::Named && !decl.m_Target.m_Args &&
          local_type(target)) {
        // D702: one spelling per place.
        std::string message = "conformance statement for " + target;
        message += " in its own module; list it on the declaration: `";
        message += list_form(target);
        message += '`';
        return FailNonThrowing(source, "E0415", message, decl.m_Span);
      }
      if (decl.m_Target.m_Form == Type::Form::Named && decl.m_Target.m_Args) {
        // D725: a conformance covers every instance of a generic type (spec 11,
        // D479); one instance cannot conform alone (no specialization). A local
        // type lists it on its declaration (D702), a foreign one writes the
        // statement for the bare template.
        const std::string bare = decl.m_Target.m_Name.Str();
        const bool local = local_type(bare);
        const bool generic =
            !local ||
            std::ranges::any_of(module.m_Structures,
                                [&](const auto& s) {
                                  return s.m_Name == bare && !s.m_Generics.empty();
                                }) ||
            std::ranges::any_of(module.m_Enumerations, [&](const auto& en) {
              return en.m_Name == bare && !en.m_Generics.empty();
            });
        std::string message = "a conformance statement names one instance of ";
        message += generic ? "generic type '" : "type '";
        message += bare;
        message += "'; a conformance covers every instance: ";
        if (local) {
          message += "list it on the declaration: `";
          message += list_form(bare);
          message += '`';
        } else {
          message += "write `";
          message += bare;
          message += " impl ";
          message += written;
          message += ";`";
        }
        message += " (conditional conformance is a later addition)";
        return FailNonThrowing(source, "E0102", message, decl.m_TargetSpan);
      }
      if (decl.m_Target.m_Form != Type::Form::Named) {
        return FailNonThrowing(
            source, "E0901",
            "a conformance statement for a compound type is not implemented; "
            "name a primitive, struct or enum",
            decl.m_TargetSpan);
      }
      StatementRecord impl;
      impl.m_InterfaceType = decl.m_InterfaceType;
      impl.m_Target = decl.m_Target;
      impl.m_Span = decl.m_Span;
      impl.m_InterfaceSpan = decl.m_InterfaceSpan;
      impl.m_TargetSpan = decl.m_TargetSpan;
      impl.m_TargetConditions = decl.m_TargetConditions;
      impl.m_StatementGenerics = decl.m_StatementGenerics;
      impl.m_UnsafeMarker = decl.m_UnsafeMarker;
      decl.m_StatementRecord = module.m_StatementRecords.size();
      module.m_StatementRecords.push_back(std::move(impl));
      made.emplace_back(target, *decl.m_StatementRecord);
      return SemaBailKind::None;
    });
    if (decl.m_Poisoned) {
      failed.insert(target);
    }
  }
  if (made.empty() && failed.empty()) {
    return;
  }
  // The statements of T whose interface declares `name` (requirement or
  // associated type), in statement order; the first statement for T when none
  // does (E0413 there). One `fn T.m` meets every same-named requirement (spec
  // 11, like the list form).
  const auto owners_of = [&](const std::string& target, const std::string& name,
                             bool type) -> std::vector<size_t> {
    std::optional<size_t> first;
    std::vector<size_t> owners;
    for (const auto& [spelled, index] : made) {
      if (spelled != target) {
        continue;
      }
      first = first ? first : index;
      const auto* interface = FindWrittenInterface(
          program, unit, module.m_StatementRecords[index].m_InterfaceType);
      if (interface && (type ? std::ranges::any_of(interface->m_Types,
                                                   [&](const auto& a) {
                                                     return a.m_Name == name;
                                                   })
                             : std::ranges::any_of(interface->m_Requirements,
                                                   [&](const auto& r) {
                                                     return r.m_Name == name;
                                                   }))) {
        owners.push_back(index);
      }
    }
    if (owners.empty() && first) {
      owners.push_back(*first);
    }
    return owners;
  };
  const auto owner_of = [&](const std::string& target, const std::string& name,
                            bool type) -> std::optional<size_t> {
    auto owners = owners_of(target, name, type);
    return owners.empty() ? std::nullopt
                          : std::optional<size_t>(owners.front());
  };
  // IS1 A6 slice 3 (D721): a qualified member `fn u32.Mul<f32>.mul` belongs to
  // the statement of its target whose interface + args read the same as its
  // qualifier (written spelling, like D720); none -> left to the declare pass's
  // E0413.
  std::set<std::pair<size_t, std::string>> claimed;  // (statement, method)
  for (auto& f : module.m_Functions) {
    if (f.m_ConformanceStatement || !f.m_ConformanceQualifier) {
      continue;
    }
    const auto dot = f.m_Name.rfind('.');
    const auto target = f.m_Name.substr(0, dot);
    if (failed.contains(target)) {
      f.m_Poisoned = true;
      continue;
    }
    const auto* wanted =
        FindWrittenInterface(program, unit, *f.m_ConformanceQualifier);
    const auto text = QualifierText(*f.m_ConformanceQualifier);
    // D726: else the same type + interface + args read through any alias /
    // path.
    const auto canonical_target = SpellingKey(program, unit, Type{target});
    const auto canonical_qualifier =
        SpellingKey(program, unit, *f.m_ConformanceQualifier);
    for (const auto& [spelled, index] : made) {
      const auto& written = module.m_StatementRecords[index].m_InterfaceType;
      const bool same_target =
          spelled == target ||
          (canonical_target &&
           SpellingKey(program, unit, Type{spelled}) == canonical_target);
      const bool same_qualifier =
          (wanted && FindWrittenInterface(program, unit, written) == wanted &&
           QualifierText(written) == text) ||
          (canonical_qualifier &&
           SpellingKey(program, unit, written) == canonical_qualifier);
      if (same_target && same_qualifier) {
        f.m_ConformanceStatement = index;
        claimed.emplace(index, f.m_Name.substr(dot + 1));
        break;
      }
    }
  }
  for (auto& f : module.m_Functions) {
    if (f.m_ConformanceStatement || f.m_ConformanceQualifier) {
      continue;
    }
    const auto dot = f.m_Name.rfind('.');
    if (dot == std::string::npos) {
      continue;
    }
    const auto target = f.m_Name.substr(0, dot);
    if (failed.contains(target)) {
      f.m_Poisoned = true;  // the statement's own error is reported
      continue;
    }
    const auto method = f.m_Name.substr(dot + 1);
    auto owners = owners_of(target, method, false);
    // A requirement a qualified member meets is not met twice (D721).
    const auto before = owners.size();
    std::erase_if(owners,
                  [&](size_t i) { return claimed.contains({i, method}); });
    if (before && owners.empty()) {
      recovery.Enter(source, f, [&]() -> SemaBailKind {
        return FailNonThrowing(
            source, "E0416",
            "method '" + f.m_Name +
                "' is already met by a qualified member of the same "
                "conformance; keep one",
            f.m_Span);
      });
      continue;
    }
    if (!owners.empty()) {
      f.m_ConformanceStatement = owners.front();
      f.m_AlsoImplements.assign(owners.begin() + 1, owners.end());
    }
  }
  for (auto& d : module.m_AssociatedDefinitions) {
    const auto target = d.m_Owner.m_Name.Str();
    if (failed.contains(target)) {
      d.m_Poisoned = true;
      continue;
    }
    if (d.m_Statement || d.m_Poisoned) {
      continue;
    }
    std::optional<size_t> index;
    if (d.m_Interface) {
      for (const auto& [spelled, made_index] : made) {
        if (spelled == target &&
            module.m_StatementRecords[made_index].m_InterfaceType.m_Name ==
                d.m_Interface->m_Name) {
          index = made_index;
        }
      }
    } else {
      index = owner_of(target, d.m_Name, true);
    }
    if (index) {
      d.m_Statement = true;
      module.m_StatementRecords[*index].m_Types.push_back(
          AssociatedType{d.m_Name, d.m_Type, d.m_Span});
    }
  }
}

}  // namespace Agni
