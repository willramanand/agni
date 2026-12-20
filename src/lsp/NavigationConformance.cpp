#include "lsp/NavigationConformance.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "analysis/Resolution.hpp"
#include "analysis/ResolutionIndex.hpp"
#include "lsp/documents.h"
#include "lsp/server.h"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "sema/name_lookup.h"
#include "source/Span.hpp"

namespace Agni::lsp {

// The interface a bound / impl path names from `unit`, as the checker resolves
// it (shared exact_unit, c-static-assert-ed3: was a copy): the parser stores
// `a::b::Show` as `a.b.Show`; the prefix is this module's logical name, an
// import alias or an import path; a bare name = this module's. Interfaces are
// not importable by symbol (E0110), so no imported_symbol step.
std::pair<const Interface*, const Unit*> InterfaceNamed(
    const Program& program, const Unit& unit, const std::string& path) {
  const Unit* home = &unit;
  std::string name = path;
  if (const auto dot = path.rfind('.'); dot != std::string::npos) {
    name = path.substr(dot + 1);
    home = exact_unit(program, unit, path.substr(0, dot));
    if (!home) {
      return {nullptr, nullptr};
    }
  }
  for (const auto& interface : home->module.interfaces) {
    if (interface.name == name) {
      return {&interface, home};
    }
  }
  return {nullptr, nullptr};
}

namespace {

// IS1 C3: the bytes of the word `name` that follows `keyword` from `from` in
// `text` (an interface's name after `interface`), or an empty span.
Span WordAfter(const std::string& text, size_t from, std::string_view keyword,
               std::string_view name) {
  const auto word = [](char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
  };
  for (auto at = text.find(keyword, from); at != std::string::npos;
       at = text.find(keyword, at + 1)) {
    if ((at > 0 && word(text[at - 1])) ||
        word(text[std::min(at + keyword.size(), text.size() - 1)])) {
      continue;
    }
    auto start = at + keyword.size();
    while (start < text.size() && !word(text[start])) {
      ++start;
    }
    if (text.compare(start, name.size(), name) == 0) {
      return {start, start + name.size()};
    }
    return {};
  }
  return {};
}

// The unit whose module holds `interface` (pointer into its interfaces), or
// null.
const Unit* UnitDeclaring(const Program& program, const Interface* interface) {
  for (const auto& unit : program.units) {
    const auto& all = unit->module.interfaces;
    if (!all.empty() && &all.front() <= interface && interface <= &all.back()) {
      return unit.get();
    }
  }
  return nullptr;
}

// IS1 C3: `type T.I<A>.Name = X;` -> the `Name` bytes (the word before the
// first `=`).
Span AssociatedNameSpan(const std::string& text,
                        const AssociatedDefinition& definition) {
  const auto end = std::min(definition.span.m_End, text.size());
  const auto equals = text.find('=', definition.span.m_Start);
  if (equals == std::string::npos || equals >= end) {
    return {};
  }
  auto stop = equals;
  while (stop > definition.span.m_Start &&
         std::isspace(static_cast<unsigned char>(text[stop - 1]))) {
    --stop;
  }
  return {stop - std::min(stop, definition.name.size()), stop};
}

// The `fn T.m` methods meeting requirement `requirement` of `owner` in every
// unit: statement
// (`u32 impl I;`, D715) methods through Function::conformance_statement,
// list conformances (`struct S impl I`) through Program::conformance_methods
// (IS1 C3).
std::vector<Location> RequirementMethods(const Program& program,
                                         const Interface& owner,
                                         const Function& requirement) {
  std::vector<Location> out;
  std::set<std::pair<std::string, size_t>> seen;
  const auto add = [&](const Unit& unit, const Function& function) {
    const auto described = describe(unit, function);
    if (!seen.emplace(described.target, described.declaration.m_Start).second) {
      return;
    }
    Location where;
    where.m_File = described.target;
    where.m_Bytes = described.declaration;
    out.push_back(std::move(where));
  };
  const auto suffix = "." + requirement.name;
  for (const auto& unit : program.units) {
    for (const auto& function : unit->module.functions) {
      if (!function.conformance_statement || !function.name.ends_with(suffix) ||
          *function.conformance_statement >=
              unit->module.statement_records.size()) {
        continue;
      }
      const auto& record =
          unit->module.statement_records[*function.conformance_statement];
      if (InterfaceNamed(program, *unit, record.interface_type.name).first ==
          &owner) {
        add(*unit, function);
      }
    }
  }
  for (const auto& [key, value] : program.conformance_methods) {
    if (std::get<0>(key) != &owner || std::get<3>(key) != requirement.name ||
        !value.first) {
      continue;
    }
    for (const auto& unit : program.units) {
      const auto& functions = unit->module.functions;
      if (!functions.empty() && value.first >= &functions.front() &&
          value.first <= &functions.back()) {
        add(*unit, *value.first);
        break;
      }
    }
  }
  return out;
}

std::string InterfaceSummary(const Interface& interface) {
  // R5.7b (D840): an `unsafe interface` says so (implementing it is the unsafe
  // act).
  std::string text = std::string("```agni\n") +
                     (interface.unsafe_interface ? "unsafe " : "") +
                     "interface " + interface.name + "\n```";
  std::string needs;
  for (const auto& type : interface.types) {
    needs +=
        (needs.empty() ? "" : ", ") + std::string("`type ") + type.name + "`";
  }
  for (const auto& requirement : interface.requirements) {
    needs += (needs.empty() ? "" : ", ") + std::string("`fn ") +
             requirement.name + "`";
  }
  return needs.empty() ? text : text + "\n\nRequires " + needs + ".";
}

}  // namespace

// The interface an associated definition belongs to: its qualifier, else the
// one conformance of its owner in `unit` whose interface declares the name (the
// checker's short-form rule).
const Interface* AssociatedInterface(const Program& program, const Unit& unit,
                                     const AssociatedDefinition& definition) {
  if (definition.interface) {
    return InterfaceNamed(program, unit, definition.interface->name).first;
  }
  const std::string owner = definition.owner.name;
  for (const auto& c : unit.module.conformances) {
    if (std::string(c.target.name) != owner) {
      continue;
    }
    const auto* interface =
        InterfaceNamed(program, unit, c.interface_type.name).first;
    if (interface &&
        std::any_of(interface->types.begin(), interface->types.end(),
                    [&](const AssociatedType& t) {
                      return t.name == definition.name;
                    })) {
      return interface;
    }
  }
  return nullptr;
}

// IS1 C3: the requirement(s) `function` meets, as `Drawable.draw` texts: a list
// conformance's method (Program::conformance_methods) or a statement method.
std::vector<std::string> SatisfiedRequirements(const Program& program,
                                               const Unit& unit,
                                               const Function& function) {
  std::vector<std::string> out;
  if (function.conformance_statement &&
      *function.conformance_statement < unit.module.statement_records.size()) {
    const auto& record =
        unit.module.statement_records[*function.conformance_statement];
    if (const auto* interface =
            InterfaceNamed(program, unit, record.interface_type.name).first) {
      out.push_back(interface->name + "." +
                    function.name.substr(function.name.rfind('.') + 1));
    }
  }
  for (const auto& [key, value] : program.conformance_methods) {
    if (value.first == &function && std::get<0>(key)) {
      auto text = std::get<0>(key)->name + "." + std::get<3>(key);
      if (std::find(out.begin(), out.end(), text) == out.end()) {
        out.push_back(std::move(text));
      }
    }
  }
  return out;
}

// IS1 C3 sites with no SymbolReference: a conformance list item / statement
// interface
// (`struct S impl Drawable`, `u32 impl Hash;`), the name of `type T[.I<A>].Name
// = X;` and an interface requirement's name. `targets` = what go-to-definition
// offers (declaration first).
std::optional<ConformanceSite> FindConformanceSite(const Analysis& analysis,
                                                   size_t offset) {
  if (!analysis.program || analysis.program->units.empty()) {
    return std::nullopt;
  }
  const auto& program = *analysis.program;
  const auto& unit = *program.units[0];
  const auto& text = analysis.source->m_Text;
  const auto contains = [&](Span span) {
    return span.m_Start <= offset && offset < span.m_End;
  };
  const auto interface_location = [&](const Interface& interface,
                                      const Unit& home) {
    Location where;
    where.m_File = home.source->m_Path;
    where.m_Bytes = WordAfter(home.source->m_Text, interface.span.m_Start,
                            "interface", interface.name);
    if (where.m_Bytes.m_End == 0) {
      where.m_Bytes = interface.span;
    }
    return where;
  };
  for (const auto& c : unit.module.conformances) {
    // The interface path only (is1-c3 review): a type argument (`T` in `impl
    // Into<T>`) is the generic site's / a type reference's, not the
    // interface's.
    Span path = c.interface_span;
    if (const auto open = text.find('<', path.m_Start);
        open != std::string::npos && open < path.m_End) {
      path.m_End = open;
    }
    if (!contains(path)) {
      continue;
    }
    const auto [interface, home] =
        InterfaceNamed(program, unit, c.interface_type.name);
    if (!interface) {
      return std::nullopt;
    }
    ConformanceSite site{path, InterfaceSummary(*interface), {}};
    site.note += "\n\n`" + display_type(c.target) + "` conforms to `" +
                 display_type(c.interface_type) + "`" +
                 (c.statement ? " (statement)." : " (declaration list).");
    site.targets.push_back(interface_location(*interface, *home));
    return site;
  }
  for (const auto& definition : unit.module.associated_definitions) {
    const auto name = AssociatedNameSpan(text, definition);
    if (!contains(name)) {
      continue;
    }
    const auto* interface = AssociatedInterface(program, unit, definition);
    const auto resolved =
        definition.resolved ? definition.resolved : definition.type;
    // The head as spelled (is1-c3 review): `Holder.Item`, `u32.Show.Item`, not
    // the internal `main.Holder` nor a dropped `.I<A>` qualifier.
    std::string head = definition.name;
    if (const auto keyword = text.find("type", definition.span.m_Start);
        keyword != std::string::npos && keyword + 4 < name.m_Start) {
      auto from = keyword + 4;
      while (from < name.m_Start &&
             std::isspace(static_cast<unsigned char>(text[from]))) {
        ++from;
      }
      head = text.substr(from, name.m_End - from);
    }
    ConformanceSite site{
        name,
        "```agni\ntype " + head + " = " + display_type(*resolved) + "\n```",
        {}};
    if (!interface) {
      site.note += "\n\nNo conformance of `" + display_type(definition.owner) +
                   "` declares `" + definition.name + "`.";
      return site;
    }
    site.note += "\n\nAssociated type `" + definition.name + "` of `" +
                 display_type(definition.owner) + "` for `" + interface->name +
                 "`.";
    const auto* home = UnitDeclaring(program, interface);
    for (const auto& type : interface->types) {
      if (type.name == definition.name && home) {
        Location where;
        where.m_File = home->source->m_Path;
        where.m_Bytes = type.span;
        site.targets.push_back(std::move(where));
      }
    }
    return site;
  }
  for (const auto& interface : unit.module.interfaces) {
    for (const auto& requirement : interface.requirements) {
      const auto at = describe(unit, requirement).declaration;
      if (!contains(at)) {
        continue;
      }
      const auto methods = RequirementMethods(program, interface, requirement);
      ConformanceSite site{
          at,
          "```agni\n" + interface.name + "." + requirement.name +
              "\n```\n\nRequirement `" + requirement.name + "` of interface `" +
              interface.name + "`, met by " + std::to_string(methods.size()) +
              (methods.size() == 1 ? " method." : " methods."),
          {}};
      Location self;
      self.m_File = unit.source->m_Path;
      self.m_Bytes = at;
      site.targets.push_back(std::move(self));
      site.targets.insert(site.targets.end(), methods.begin(), methods.end());
      site.requirement = true;
      return site;
    }
  }
  return std::nullopt;
}

// The conformance methods (`fn X.m` for `X impl I`) implementing the interface
// requirement `found` names (its declaration), in every unit; empty when
// `found` is not a requirement (c-static-assert-ed4).
std::vector<Location> InterfaceImplMethods(
    const std::optional<Program>& program, const SymbolReference& found) {
  std::vector<Location> out;
  if (!program || found.kind != SymbolReference::Function) {
    return out;
  }
  const Interface* owner = nullptr;
  const Function* requirement = nullptr;
  for (const auto& unit : program->units) {
    if (unit->source->m_Path != found.target) {
      continue;
    }
    for (const auto& interface : unit->module.interfaces) {
      for (const auto& r : interface.requirements) {
        const auto at = describe(*unit, r).declaration;
        if (at.m_Start == found.declaration.m_Start &&
            at.m_End == found.declaration.m_End) {
          owner = &interface;
          requirement = &r;
        }
      }
    }
  }
  if (!requirement) {
    return out;
  }
  return RequirementMethods(*program, *owner, *requirement);
}

std::vector<Location> Server::RequirementSites(
    const Analysis& analysis, size_t offset,
    const SymbolReference* found) const {
  if (found) {
    auto methods = InterfaceImplMethods(analysis.program, *found);
    if (methods.empty()) {
      return methods;
    }
    Location self;
    self.m_File = found->target;
    self.m_Bytes = found->declaration;
    methods.insert(methods.begin(), std::move(self));
    return methods;
  }
  if (auto site = FindConformanceSite(analysis, offset);
      site && site->requirement) {
    return std::move(site->targets);
  }
  return {};
}

}  // namespace Agni::lsp
