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
#include "lsp/Documents.hpp"
#include "lsp/Server.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "sema/NameLookup.hpp"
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
    home = ExactUnit(program, unit, path.substr(0, dot));
    if (!home) {
      return {nullptr, nullptr};
    }
  }
  for (const auto& interface : home->m_Module.m_Interfaces) {
    if (interface.m_Name == name) {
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
  for (const auto& unit : program.m_Units) {
    const auto& all = unit->m_Module.m_Interfaces;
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
  const auto end = std::min(definition.m_Span.m_End, text.size());
  const auto equals = text.find('=', definition.m_Span.m_Start);
  if (equals == std::string::npos || equals >= end) {
    return {};
  }
  auto stop = equals;
  while (stop > definition.m_Span.m_Start &&
         std::isspace(static_cast<unsigned char>(text[stop - 1]))) {
    --stop;
  }
  return {stop - std::min(stop, definition.m_Name.size()), stop};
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
    const auto described = Describe(unit, function);
    if (!seen.emplace(described.m_Target, described.m_Declaration.m_Start).second) {
      return;
    }
    Location where;
    where.m_File = described.m_Target;
    where.m_Bytes = described.m_Declaration;
    out.push_back(std::move(where));
  };
  const auto suffix = "." + requirement.m_Name;
  for (const auto& unit : program.m_Units) {
    for (const auto& function : unit->m_Module.m_Functions) {
      if (!function.m_ConformanceStatement || !function.m_Name.ends_with(suffix) ||
          *function.m_ConformanceStatement >=
              unit->m_Module.m_StatementRecords.size()) {
        continue;
      }
      const auto& record =
          unit->m_Module.m_StatementRecords[*function.m_ConformanceStatement];
      if (InterfaceNamed(program, *unit, record.m_InterfaceType.m_Name).first ==
          &owner) {
        add(*unit, function);
      }
    }
  }
  for (const auto& [key, value] : program.m_ConformanceMethods) {
    if (std::get<0>(key) != &owner || std::get<3>(key) != requirement.m_Name ||
        !value.first) {
      continue;
    }
    for (const auto& unit : program.m_Units) {
      const auto& functions = unit->m_Module.m_Functions;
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
                     (interface.m_UnsafeInterface ? "unsafe " : "") +
                     "interface " + interface.m_Name + "\n```";
  std::string needs;
  for (const auto& type : interface.m_Types) {
    needs +=
        (needs.empty() ? "" : ", ") + std::string("`type ") + type.m_Name + "`";
  }
  for (const auto& requirement : interface.m_Requirements) {
    needs += (needs.empty() ? "" : ", ") + std::string("`fn ") +
             requirement.m_Name + "`";
  }
  return needs.empty() ? text : text + "\n\nRequires " + needs + ".";
}

}  // namespace

// The interface an associated definition belongs to: its qualifier, else the
// one conformance of its owner in `unit` whose interface declares the name (the
// checker's short-form rule).
const Interface* AssociatedInterface(const Program& program, const Unit& unit,
                                     const AssociatedDefinition& definition) {
  if (definition.m_Interface) {
    return InterfaceNamed(program, unit, definition.m_Interface->m_Name).first;
  }
  const std::string owner = definition.m_Owner.m_Name;
  for (const auto& c : unit.m_Module.m_Conformances) {
    if (std::string(c.m_Target.m_Name) != owner) {
      continue;
    }
    const auto* interface =
        InterfaceNamed(program, unit, c.m_InterfaceType.m_Name).first;
    if (interface &&
        std::any_of(interface->m_Types.begin(), interface->m_Types.end(),
                    [&](const AssociatedType& t) {
                      return t.m_Name == definition.m_Name;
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
  if (function.m_ConformanceStatement &&
      *function.m_ConformanceStatement < unit.m_Module.m_StatementRecords.size()) {
    const auto& record =
        unit.m_Module.m_StatementRecords[*function.m_ConformanceStatement];
    if (const auto* interface =
            InterfaceNamed(program, unit, record.m_InterfaceType.m_Name).first) {
      out.push_back(interface->m_Name + "." +
                    function.m_Name.substr(function.m_Name.rfind('.') + 1));
    }
  }
  for (const auto& [key, value] : program.m_ConformanceMethods) {
    if (value.first == &function && std::get<0>(key)) {
      auto text = std::get<0>(key)->m_Name + "." + std::get<3>(key);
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
  if (!analysis.program || analysis.program->m_Units.empty()) {
    return std::nullopt;
  }
  const auto& program = *analysis.program;
  const auto& unit = *program.m_Units[0];
  const auto& text = analysis.source->m_Text;
  const auto contains = [&](Span span) {
    return span.m_Start <= offset && offset < span.m_End;
  };
  const auto interface_location = [&](const Interface& interface,
                                      const Unit& home) {
    Location where;
    where.m_File = home.m_Source->m_Path;
    where.m_Bytes = WordAfter(home.m_Source->m_Text, interface.m_Span.m_Start,
                            "interface", interface.m_Name);
    if (where.m_Bytes.m_End == 0) {
      where.m_Bytes = interface.m_Span;
    }
    return where;
  };
  for (const auto& c : unit.m_Module.m_Conformances) {
    // The interface path only (is1-c3 review): a type argument (`T` in `impl
    // Into<T>`) is the generic site's / a type reference's, not the
    // interface's.
    Span path = c.m_InterfaceSpan;
    if (const auto open = text.find('<', path.m_Start);
        open != std::string::npos && open < path.m_End) {
      path.m_End = open;
    }
    if (!contains(path)) {
      continue;
    }
    const auto [interface, home] =
        InterfaceNamed(program, unit, c.m_InterfaceType.m_Name);
    if (!interface) {
      return std::nullopt;
    }
    ConformanceSite site{path, InterfaceSummary(*interface), {}};
    site.note += "\n\n`" + DisplayType(c.m_Target) + "` conforms to `" +
                 DisplayType(c.m_InterfaceType) + "`" +
                 (c.m_Statement ? " (statement)." : " (declaration list).");
    site.targets.push_back(interface_location(*interface, *home));
    return site;
  }
  for (const auto& definition : unit.m_Module.m_AssociatedDefinitions) {
    const auto name = AssociatedNameSpan(text, definition);
    if (!contains(name)) {
      continue;
    }
    const auto* interface = AssociatedInterface(program, unit, definition);
    const auto resolved =
        definition.m_Resolved ? definition.m_Resolved : definition.m_Type;
    // The head as spelled (is1-c3 review): `Holder.Item`, `u32.Show.Item`, not
    // the internal `main.Holder` nor a dropped `.I<A>` qualifier.
    std::string head = definition.m_Name;
    if (const auto keyword = text.find("type", definition.m_Span.m_Start);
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
        "```agni\ntype " + head + " = " + DisplayType(*resolved) + "\n```",
        {}};
    if (!interface) {
      site.note += "\n\nNo conformance of `" + DisplayType(definition.m_Owner) +
                   "` declares `" + definition.m_Name + "`.";
      return site;
    }
    site.note += "\n\nAssociated type `" + definition.m_Name + "` of `" +
                 DisplayType(definition.m_Owner) + "` for `" + interface->m_Name +
                 "`.";
    const auto* home = UnitDeclaring(program, interface);
    for (const auto& type : interface->m_Types) {
      if (type.m_Name == definition.m_Name && home) {
        Location where;
        where.m_File = home->m_Source->m_Path;
        where.m_Bytes = type.m_Span;
        site.targets.push_back(std::move(where));
      }
    }
    return site;
  }
  for (const auto& interface : unit.m_Module.m_Interfaces) {
    for (const auto& requirement : interface.m_Requirements) {
      const auto at = Describe(unit, requirement).m_Declaration;
      if (!contains(at)) {
        continue;
      }
      const auto methods = RequirementMethods(program, interface, requirement);
      ConformanceSite site{
          at,
          "```agni\n" + interface.m_Name + "." + requirement.m_Name +
              "\n```\n\nRequirement `" + requirement.m_Name + "` of interface `" +
              interface.m_Name + "`, met by " + std::to_string(methods.size()) +
              (methods.size() == 1 ? " method." : " methods."),
          {}};
      Location self;
      self.m_File = unit.m_Source->m_Path;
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
  if (!program || found.m_Kind != SymbolReference::Kind::Function) {
    return out;
  }
  const Interface* owner = nullptr;
  const Function* requirement = nullptr;
  for (const auto& unit : program->m_Units) {
    if (unit->m_Source->m_Path != found.m_Target) {
      continue;
    }
    for (const auto& interface : unit->m_Module.m_Interfaces) {
      for (const auto& r : interface.m_Requirements) {
        const auto at = Describe(*unit, r).m_Declaration;
        if (at.m_Start == found.m_Declaration.m_Start &&
            at.m_End == found.m_Declaration.m_End) {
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
    self.m_File = found->m_Target;
    self.m_Bytes = found->m_Declaration;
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
