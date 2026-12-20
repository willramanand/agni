#include "sema/passes/conformance_declarations.h"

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
#include "sema/member_lookup.h"
#include "sema/passes/declaration_recovery.h"
#include "sema/passes/marker_declarations.h"
#include "sema/types/aliases.h"
#include "source/SourceFile.hpp"

namespace Agni {

// IS1 A8 (D727, user 2026-11-22): one spelling for a generic owner's members,
// the owner's params implicit (`fn Holder.I<A>.m`, D476); written args are no
// specialization (D725).
SemaBailKind RejectExplicitOwnerArgs(Program& program, Unit& unit) {
  for (const auto& written : unit.module.explicit_owner_args) {
    // The owner's declaration read in its module's own lists (an imported
    // module's types may not be registered yet while this unit declares).
    std::string dotted =
        written.owner;  // `q::Holder` -> `q.Holder` (FindModuleMember)
    for (auto at = dotted.find("::"); at != std::string::npos;
         at = dotted.find("::", at)) {
      dotted.replace(at, 2, ".");
    }
    const Module* home = &unit.module;
    std::string local = dotted;
    if (auto member = FindModuleMember(program, unit, dotted)) {
      home = member->first;
      local = member->second;
    }
    const std::vector<GenericParam>* generics = nullptr;
    const char* keyword = "enum ";
    for (const auto& st : home->structures) {
      if (st.name == local && !st.generics.empty()) {
        generics = &st.generics;
        keyword = "struct ";
      }
    }
    for (const auto& en : home->enumerations) {
      if (en.name == local && !en.generics.empty()) {
        generics = &en.generics;
      }
    }
    // D1071: `fn List<T>.clear` on `struct List<linear T>` re-spells the params
    // without `linear` to narrow the member (merge_owner_bounds); only that
    // owner accepts it.
    if (generics && !written.respell.empty() &&
        written.respell.size() == generics->size() &&
        std::ranges::any_of(*generics,
                            [](const auto& g) { return g.linear; }) &&
        std::ranges::equal(
            written.respell, *generics,
            [](const auto& n, const auto& g) { return n == g.name; })) {
      continue;
    }
    // A generic alias owner (`type Twin<T> = Holder<T>`) names its own params;
    // members on it never get those params (hardening-debt), so the suggestion
    // names the target.
    std::string suggestion = written.suggestion;
    for (const auto& al : home->aliases) {
      if (al.name == local && !al.generics.empty()) {
        generics = &al.generics;
        keyword = "type ";
        const size_t head = suggestion.find(' ') + 1;  // after `fn ` / `type `
        if (al.target.form == Type::Named && head != 0 &&
            suggestion.compare(head, written.owner.size(), written.owner) ==
                0) {
          std::string target = al.target.name;
          for (auto at = target.find('.'); at != std::string::npos;
               at = target.find('.', at + 2)) {
            target.replace(at, 1, "::");
          }
          const auto qualifier = written.owner.rfind("::");
          if (target.find("::") == std::string::npos &&
              qualifier != std::string::npos) {
            target.insert(0, written.owner, 0, qualifier + 2);
          }
          suggestion.replace(head, written.owner.size(), target);
        }
      }
    }
    std::string message;
    if (generics) {
      std::string params;
      for (const auto& g : *generics) {
        params += (params.empty() ? "" : ", ") + g.name;
      }
      message = "parameters come from `" + std::string(keyword) +
                written.owner + '<' + params + ">`; write `";
      message += suggestion;
      message += '`';
    } else {
      message = "`" + written.owner + "` takes no parameters here; write `" +
                written.suggestion + '`';
    }
    return FailNonThrowing(*unit.source, "E0419", message, written.span);
  }
  return SemaBailKind::None;
}
void BindConformanceStatements(Program& program, Unit& unit,
                               DeclarationRecovery& recovery) {
  auto& module = unit.module;
  auto& source = *unit.source;
  const auto local_type = [&](const std::string& name) {
    return std::ranges::any_of(module.structures,
                               [&](const auto& s) { return s.name == name; }) ||
           std::ranges::any_of(module.enumerations,
                               [&](const auto& e) { return e.name == name; });
  };
  // (target spelling, statement record index) of each checked statement; failed
  // targets.
  std::vector<std::pair<std::string, size_t>> made;
  std::set<std::string> failed;
  for (auto& decl : module.conformances) {
    if (!decl.statement) {
      continue;
    }
    const std::string target = decl.target.name.str();
    if (decl.statement_record) {
      made.emplace_back(target, *decl.statement_record);
      continue;
    }
    recovery.Check(source, decl, [&]() -> SemaBailKind {
      const std::string path = decl.interface_type.name;
      if (decl.negated || IsMarkerOverride(unit, decl)) {
        return SemaBailKind::None;  // H4.1 / LC3 / LC6: capability override or opt-out
      }
      if (path == "Plain" &&
          !FindWrittenInterface(program, unit, decl.interface_type)) {
        // D575: the same refusal as the list form, before placement rules.
        return FailNonThrowing(
            source, "E0832",
            "'Plain' is inferred from the type's layout and cannot be "
            "implemented",
            decl.interface_span);
      }
      // is1-a7 review: hints print the interface with its args (`Mul<f32>`).
      const std::string written = qualifier_text(decl.interface_type);
      // The list form of a local type: `struct Holder<T> impl I { .. }` (D702).
      const auto list_form = [&](const std::string& name) {
        const std::vector<GenericParam>* generics = nullptr;
        std::string text = "struct ";
        for (const auto& s : module.structures) {
          if (s.name == name) {
            generics = &s.generics;
          }
        }
        for (const auto& en : module.enumerations) {
          if (en.name == name) {
            generics = &en.generics;
            text = "enum ";
          }
        }
        text += name;
        if (generics && !generics->empty()) {
          for (size_t i = 0; i < generics->size(); ++i) {
            text += (i ? ", " : "<") + (*generics)[i].name;
          }
          text += '>';
        }
        text += " impl ";
        text += written;
        text += " { .. }";
        return text;
      };
      if (decl.target.form == Type::Named && !decl.target.args &&
          local_type(target)) {
        // D702: one spelling per place.
        std::string message = "conformance statement for " + target;
        message += " in its own module; list it on the declaration: `";
        message += list_form(target);
        message += '`';
        return FailNonThrowing(source, "E0415", message, decl.span);
      }
      if (decl.target.form == Type::Named && decl.target.args) {
        // D725: a conformance covers every instance of a generic type (spec 11,
        // D479); one instance cannot conform alone (no specialization). A local
        // type lists it on its declaration (D702), a foreign one writes the
        // statement for the bare template.
        const std::string bare = decl.target.name.str();
        const bool local = local_type(bare);
        const bool generic =
            !local ||
            std::ranges::any_of(module.structures,
                                [&](const auto& s) {
                                  return s.name == bare && !s.generics.empty();
                                }) ||
            std::ranges::any_of(module.enumerations, [&](const auto& en) {
              return en.name == bare && !en.generics.empty();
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
        return FailNonThrowing(source, "E0102", message, decl.target_span);
      }
      if (decl.target.form != Type::Named) {
        return FailNonThrowing(
            source, "E0901",
            "a conformance statement for a compound type is not implemented; "
            "name a primitive, struct or enum",
            decl.target_span);
      }
      StatementRecord impl;
      impl.interface_type = decl.interface_type;
      impl.target = decl.target;
      impl.span = decl.span;
      impl.interface_span = decl.interface_span;
      impl.target_span = decl.target_span;
      impl.target_conditions = decl.target_conditions;
      impl.statement_generics = decl.statement_generics;
      impl.unsafe_marker = decl.unsafe_marker;
      decl.statement_record = module.statement_records.size();
      module.statement_records.push_back(std::move(impl));
      made.emplace_back(target, *decl.statement_record);
      return SemaBailKind::None;
    });
    if (decl.poisoned) {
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
          program, unit, module.statement_records[index].interface_type);
      if (interface && (type ? std::ranges::any_of(interface->types,
                                                   [&](const auto& a) {
                                                     return a.name == name;
                                                   })
                             : std::ranges::any_of(interface->requirements,
                                                   [&](const auto& r) {
                                                     return r.name == name;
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
  for (auto& f : module.functions) {
    if (f.conformance_statement || !f.conformance_qualifier) {
      continue;
    }
    const auto dot = f.name.rfind('.');
    const auto target = f.name.substr(0, dot);
    if (failed.contains(target)) {
      f.poisoned = true;
      continue;
    }
    const auto* wanted =
        FindWrittenInterface(program, unit, *f.conformance_qualifier);
    const auto text = qualifier_text(*f.conformance_qualifier);
    // D726: else the same type + interface + args read through any alias /
    // path.
    const auto canonical_target = SpellingKey(program, unit, Type{target});
    const auto canonical_qualifier =
        SpellingKey(program, unit, *f.conformance_qualifier);
    for (const auto& [spelled, index] : made) {
      const auto& written = module.statement_records[index].interface_type;
      const bool same_target =
          spelled == target ||
          (canonical_target &&
           SpellingKey(program, unit, Type{spelled}) == canonical_target);
      const bool same_qualifier =
          (wanted && FindWrittenInterface(program, unit, written) == wanted &&
           qualifier_text(written) == text) ||
          (canonical_qualifier &&
           SpellingKey(program, unit, written) == canonical_qualifier);
      if (same_target && same_qualifier) {
        f.conformance_statement = index;
        claimed.emplace(index, f.name.substr(dot + 1));
        break;
      }
    }
  }
  for (auto& f : module.functions) {
    if (f.conformance_statement || f.conformance_qualifier) {
      continue;
    }
    const auto dot = f.name.rfind('.');
    if (dot == std::string::npos) {
      continue;
    }
    const auto target = f.name.substr(0, dot);
    if (failed.contains(target)) {
      f.poisoned = true;  // the statement's own error is reported
      continue;
    }
    const auto method = f.name.substr(dot + 1);
    auto owners = owners_of(target, method, false);
    // A requirement a qualified member meets is not met twice (D721).
    const auto before = owners.size();
    std::erase_if(owners,
                  [&](size_t i) { return claimed.contains({i, method}); });
    if (before && owners.empty()) {
      recovery.Enter(source, f, [&]() -> SemaBailKind {
        return FailNonThrowing(
            source, "E0416",
            "method '" + f.name +
                "' is already met by a qualified member of the same "
                "conformance; keep one",
            f.span);
      });
      continue;
    }
    if (!owners.empty()) {
      f.conformance_statement = owners.front();
      f.also_implements.assign(owners.begin() + 1, owners.end());
    }
  }
  for (auto& d : module.associated_definitions) {
    const auto target = d.owner.name.str();
    if (failed.contains(target)) {
      d.poisoned = true;
      continue;
    }
    if (d.statement || d.poisoned) {
      continue;
    }
    std::optional<size_t> index;
    if (d.interface) {
      for (const auto& [spelled, made_index] : made) {
        if (spelled == target &&
            module.statement_records[made_index].interface_type.name ==
                d.interface->name) {
          index = made_index;
        }
      }
    } else {
      index = owner_of(target, d.name, true);
    }
    if (index) {
      d.statement = true;
      module.statement_records[*index].types.push_back(
          AssociatedType{d.name, d.type, d.span});
    }
  }
}

}  // namespace Agni
