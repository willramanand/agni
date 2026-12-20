#include "lsp/NavigationGenerics.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <functional>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "analysis/ResolutionIndex.hpp"
#include "lsp/NavigationConformance.hpp"
#include "lsp/documents.h"
#include "lsp/server.h"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/GenericParam.hpp"
#include "source/Span.hpp"
#include "syntax/Token.hpp"

namespace Agni::lsp {
namespace {

// End of the declaration whose generic parameters start at `from`: the `}`
// closing its first
// `{` (struct / enum, `braced`) or its first `;` outside brackets (alias). 0 =
// not found (recovered source): the parameters then stay unchecked for hover /
// tokens.
size_t DeclarationEnd(const std::vector<Token>& tokens, size_t from,
                      bool braced) {
  auto at = std::lower_bound(
      tokens.begin(), tokens.end(), from,
      [](const Token& t, size_t offset) { return t.span.m_Start < offset; });
  int depth = 0;
  for (; at != tokens.end() && at->kind != Token::kEnd; ++at) {
    if (at->kind != Token::kSymbol) {
      continue;
    }
    const auto& s = at->text;
    if (s == "{" || s == "(" || s == "[") {
      ++depth;
    } else if (s == "}" || s == ")" || s == "]") {
      if (--depth <= 0 && braced && s == "}") {
        return at->span.m_End;
      }
    } else if (!braced && s == ";" && depth == 0) {
      return at->span.m_End;
    }
  }
  return 0;
}

// `T.Name` hover (c-fmt-generics2): the projection, the bound interface
// declaring `Name` and, per conformance to it in this module, the type the
// checker resolved `Name` to. A name no bound declares (a typo `T.Itme`, a
// method) says so instead (c-generic-methods).
std::string ProjectionHover(const Program& program, const Unit& declaring,
                            const GenericParam& param, std::string_view owner,
                            const std::string& name) {
  const std::string code = "```agni\n" + param.name + "." + name + "\n```\n\n";
  const auto bound = BoundDeclaring(program, declaring, param, name).interface;
  if (!bound) {
    return code + "Unknown associated type `" + name +
           "`: no bound of type parameter `" + param.name + "` of `" +
           std::string(owner) + "` declares it" +
           (param.bounds.empty() ? " (no bound)." : ".");
  }
  std::string text = code + "Associated type `" + name +
                     "` of type parameter `" + param.name + "` of `" +
                     std::string(owner) + "`, declared by bound `" +
                     bound->name + "`.";
  std::string instances;
  for (const auto& unit : program.units) {
    for (const auto& record : unit->module.statement_records) {
      // Same interface, not just the same last name (c-static-assert-ed review
      // nit).
      if (InterfaceNamed(program, *unit, record.interface_type.name).first !=
          bound) {
        continue;
      }
      for (const auto& type : record.types) {
        const auto& resolved = type.resolved ? type.resolved : type.type;
        if (type.name == name && resolved) {
          instances += "\n- `" + display_type(record.target) + "`: `" +
                       display_type(*resolved) + "`";
        }
      }
    }
  }
  // IS1 C3: list conformances' `type T.Name = X;` (statement ones are
  // conformance types above).
  for (const auto& unit : program.units) {
    for (const auto& definition : unit->module.associated_definitions) {
      if (definition.statement || definition.name != name ||
          AssociatedInterface(program, *unit, definition) != bound) {
        continue;
      }
      const auto& resolved =
          definition.resolved ? definition.resolved : definition.type;
      instances += "\n- `" + display_type(definition.owner) + "`: `" +
                   display_type(*resolved) + "`";
    }
  }
  return instances.empty() ? text : text + "\n\nPer conformance:" + instances;
}

// The text between `<` at `open` and its matching `>` split at top-level commas
// (`u8, u64` ->
// {"u8", "u64"}); empty when unbalanced.
std::vector<std::string> SplitTypeArgs(std::string_view text, size_t open) {
  std::vector<std::string> args;
  std::string current;
  int depth = 0;
  for (size_t i = open; i < text.size(); ++i) {
    const char c = text[i];
    if (c == '<' && depth++ == 0) {
      continue;
    }
    if (c == '>' && --depth == 0) {
      args.push_back(current);
      return args;
    }
    if (c == ',' && depth == 1) {
      args.push_back(current);
      current.clear();
      continue;
    }
    if (!(c == ' ' && current.empty())) {
      current += c;
    }
  }
  return {};
}

}  // namespace

std::vector<GenericSite> GenericSites(const Module& module,
                                      const std::vector<Token>& tokens) {
  std::vector<GenericSite> sites;
  const auto add = [&](const std::vector<GenericParam>& params,
                       std::string_view owner, size_t scope_end,
                       bool const_checked = false) {
    for (const auto& param : params) {
      sites.push_back({&param, owner, scope_end, const_checked});
    }
  };
  // The real end, found once per declaration, so hovers past it prune the site
  // (no rescan).
  const auto end_of = [&](const std::vector<GenericParam>& params,
                          bool braced) {
    return params.empty()
               ? 0
               : DeclarationEnd(tokens, params.back().span.m_End, braced);
  };
  for (const auto& function : module.functions) {
    add(function.generics, function.name,
        function.body ? function.body->span.m_End : 0, true);
  }
  for (const auto& structure : module.structures) {
    if (!structure.instance_of) {
      add(structure.generics, structure.name, end_of(structure.generics, true),
          true);
    }
  }
  for (const auto& enumeration : module.enumerations) {
    if (!enumeration.instance_of) {
      add(enumeration.generics, enumeration.name,
          end_of(enumeration.generics, true), true);
    }
  }
  // Generic aliases are checked (c5 slice 2, D474): the uses run to the alias's
  // `;`.
  for (const auto& alias : module.aliases) {
    add(alias.generics, alias.name, end_of(alias.generics, false));
  }
  return sites;
}

// Word tokens spelling the parameter after its declaration and up to the fn
// body's end, not after a `.` (a member of that name). Shadowing is impossible:
// a local cannot be named like a type parameter in type position, and value
// names are lowercase by convention only, so a value named `T` would also match
// (rare; accepted).
std::vector<Span> GenericUses(const std::vector<Token>& tokens,
                              const GenericSite& site) {
  std::vector<Span> uses;
  const auto& param = *site.param;
  if (site.scope_end == 0 || (param.const_type && !site.const_checked)) {
    return uses;
  }
  auto at = std::lower_bound(
      tokens.begin(), tokens.end(), param.span.m_End,
      [](const Token& t, size_t offset) { return t.span.m_Start < offset; });
  for (; at != tokens.end() && at->span.m_End <= site.scope_end; ++at) {
    if (at->kind == Token::kWord && at->text == param.name &&
        (at == tokens.begin() || std::prev(at)->text != ".")) {
      uses.push_back(at->span);
    }
  }
  return uses;
}

// A generic struct / enum name written with arguments (`Pair<u8, u64>`, c5
// D471): the instance's text (args as written, `, `-joined) and its layout when
// the checker made it. The instance is found by its key suffix `<args>` among
// the instances of the hovered template; args naming a nominal type are written
// unqualified but keyed qualified, so both sides are compared with module
// prefixes dropped (c-fmt-generics2).
std::optional<InstanceHover> DescribeInstance(const Analysis& analysis,
                                              size_t offset,
                                              const SymbolReference& found) {
  if ((found.kind != SymbolReference::Structure &&
       found.kind != SymbolReference::Enumeration) ||
      !analysis.program) {
    return std::nullopt;
  }
  const auto& tokens = analysis.layout.tokens;
  auto at = std::partition_point(
      tokens.begin(), tokens.end(),
      [&](const Token& t) { return t.span.m_End <= offset; });
  if (at == tokens.end() || at->kind != Token::kWord ||
      at + 1 == tokens.end() || at[1].text != "<") {
    return std::nullopt;
  }
  std::string args;
  int depth = 0;
  for (auto t = at + 1; t != tokens.end() && t->kind != Token::kEnd; ++t) {
    const int closes = t->text == ">" ? 1 : t->text == ">>" ? 2 : 0;
    if (t->text == "<") {
      if (depth++ == 0) {
        continue;
      }
    } else if (closes) {
      depth -= closes;
      if (depth < 0) {
        return std::nullopt;
      }
      if (depth == 0) {
        args += std::string(static_cast<size_t>(closes - 1), '>');
        break;
      }
    } else if (t->text == ";" || t->text == "{" || t->text == "(") {
      return std::nullopt;  // a comparison, not type arguments
    }
    args += t->text == "," ? ", " : t->text;
  }
  if (depth != 0 || args.empty()) {
    return std::nullopt;
  }
  InstanceHover out{at->text + "<" + args + ">", {}};
  if (at != tokens.begin() &&
      (at[-1].text == "struct" || at[-1].text == "enum" ||
       at[-1].text == "union")) {
    return out;  // the template's own header `struct Pair<A, B>`: no instance
  }
  // Nominal args are keyed qualified (`main.Pair<main.Opt<u8>, u32>`) but
  // written bare or as `dep::Opt`: qualify the written args the way the checker
  // keys them (current module's nominal -> `main.Opt`, imported symbol /
  // `alias::Name` -> its unit's module), so `a.Opt` and `b.Opt` instances stay
  // distinct (c-generic-methods; was prefixes dropped both sides).
  const auto& program = *analysis.program;
  const auto& unit = *program.units[0];
  const auto module_of = [&](size_t index) -> const std::string* {
    return index < program.units.size() ? &program.units[index]->module.name
                                        : nullptr;
  };
  const auto local_nominal = [&](std::string_view name) {
    const auto named = [&](const auto& d) {
      return d.name == name && !d.instance_of;
    };
    return std::ranges::any_of(unit.module.structures, named) ||
           std::ranges::any_of(unit.module.enumerations, named);
  };
  const auto qualified = [&](std::string_view text) {
    std::string out;
    const auto word_char = [](char c) {
      return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
    };
    for (size_t i = 0; i < text.size();) {
      if (!word_char(text[i])) {
        out += text[i++];
        continue;
      }
      size_t end = i;
      while (end < text.size() && word_char(text[end])) {
        ++end;
      }
      const std::string word(text.substr(i, end - i));
      if (text.substr(end, 2) ==
          "::") {  // `dep::Opt`: the import alias's module
        const auto alias = unit.imports.find(word);
        const auto* name =
            alias != unit.imports.end() ? module_of(alias->second) : nullptr;
        out += (name ? *name : word) + ".";
        i = end + 2;
        continue;
      }
      const bool member = !out.empty() && out.back() == '.';
      if (const auto symbol = unit.imported_symbols.find(word);
          !member && symbol != unit.imported_symbols.end() &&
          (symbol->second.kind == Unit::ImportedSymbol::Structure ||
           symbol->second.kind == Unit::ImportedSymbol::Enumeration)) {
        const auto* name = module_of(symbol->second.unit);
        out += (name ? *name + "." : std::string()) + symbol->second.name;
      } else if (!member && local_nominal(word)) {
        out += unit.module.name + "." + word;
      } else {
        out += word;
      }
      i = end;
    }
    return out;
  };
  const auto suffix = qualified("<" + args + ">");
  const auto matches = [&](const std::string& key, Span template_span) {
    const auto open = key.find('<');
    return template_span.m_Start <= found.declaration.m_Start &&
           found.declaration.m_End <= template_span.m_End &&
           open != std::string::npos && open > 0 &&
           std::string_view(key).substr(open) == suffix;
  };
  std::optional<std::string> key;
  if (found.kind == SymbolReference::Structure && program.structures) {
    for (const auto& [name, structure] : *program.structures) {
      if (structure->instance_of &&
          matches(name, structure->instance_of->span)) {
        key = name;
        break;
      }
    }
  } else if (program.enumerations) {
    for (const auto& [name, enumeration] : *program.enumerations) {
      if (enumeration->instance_of &&
          matches(name, enumeration->instance_of->span)) {
        key = name;
        break;
      }
    }
  }
  if (key && program.nominal_layouts) {
    if (const auto layout = program.nominal_layouts->find(*key);
        layout != program.nominal_layouts->end()) {
      out.facts = "Instance `" + out.text + "`: size " +
                  std::to_string(layout->second.size) + ", align " +
                  std::to_string(layout->second.align) + " (" +
                  analysis.target + ")";
    }
  }
  if (out.facts.empty()) {
    out.facts = "Instance `" + out.text + "`.";
  }
  return out;
}

// The generic parameter under `offset`: its declaration or a use (`at`), or the
// `Name` of a use `T.Name` (c-fmt-generics2: `projection` = that word's span,
// `at` = the `T`).
std::optional<GenericHit> GenericAt(const Analysis& analysis, size_t offset) {
  if (!analysis.program || analysis.program->units.empty()) {
    return std::nullopt;
  }
  const auto& tokens = analysis.layout.tokens;
  const auto inside = [&](Span span) {
    return span.m_Start <= offset && offset < span.m_End;
  };
  const auto& unit = *analysis.program->units[0];
  for (const auto& site : GenericSites(unit.module, tokens)) {
    const auto& param = *site.param;
    if (inside(param.span)) {
      return GenericHit{site, &unit, param.span, std::nullopt};
    }
    if (offset < param.span.m_End || offset >= site.scope_end) {
      continue;
    }
    for (const auto& use : GenericUses(tokens, site)) {
      if (inside(use)) {
        return GenericHit{site, &unit, use, std::nullopt};
      }
      auto next = std::partition_point(
          tokens.begin(), tokens.end(),
          [&](const Token& t) { return t.span.m_Start < use.m_End; });
      if (next != tokens.end() && next->text == "." &&
          next + 1 != tokens.end() && next[1].kind == Token::kWord &&
          inside(next[1].span)) {
        return GenericHit{site, &unit, use, next[1].span};
      }
    }
  }
  return std::nullopt;
}

// The bound interface of `param` declaring associated type `name`, that `type
// Name;` declaration and the file declaring it; interface null = no bound
// declares it. This module first (bare `Show`), then imported units
// (`shapes::Show`) (c-static-assert-ed; was units[0] only).
// `declaring` = the unit whose source declares `param` (c-static-assert-ed2
// nit: was units[0]).
BoundHit BoundDeclaring(const Program& program, const Unit& declaring,
                        const GenericParam& param, std::string_view name) {
  for (const auto& bound : param.bounds) {
    const auto [interface, home] = InterfaceNamed(program, declaring, bound);
    if (!interface) {
      continue;
    }
    for (const auto& type : interface->types) {
      if (type.name == name) {
        return {interface, &type, home->source->m_Path};
      }
    }
  }
  return {};
}

// A generic parameter's name (D559): `T: Hash + Eq` / `const N: usize` and its
// status; a use inside its fn hovers the same (D468); `T.Name` hovers the
// projection (c-fmt-generics2).
std::optional<std::pair<Span, std::string>> Server::GenericSite(
    Analysis& analysis, size_t offset) {
  const auto hit = GenericAt(analysis, offset);
  if (!hit) {
    return std::nullopt;
  }
  const auto& site = hit->site;
  const auto& param = *site.param;
  const Span at = hit->at;
  if (hit->projection) {
    const auto& source = analysis.source->m_Text;
    const auto name = source.substr(
        hit->projection->m_Start, hit->projection->m_End - hit->projection->m_Start);
    return std::make_pair(*hit->projection,
                          ProjectionHover(*analysis.program, *hit->unit, param,
                                          site.owner, std::string(name)));
  }
  {
    std::string code;
    if (param.const_type) {
      code = "const " + param.name + ": " + display_type(*param.const_type);
    } else {
      code = (param.linear ? "linear " : "") + param.name;  // D-C216 prefix
      for (size_t i = 0; i < param.bounds.size(); ++i) {
        code += (i ? " + " : ": ") + param.bounds[i];
      }
    }
    const bool checked =
        site.scope_end != 0 && (!param.const_type || site.const_checked);
    return std::make_pair(
        at, "```agni\n" + code + "\n```\n\n" +
                (param.const_type ? "Const parameter" : "Type parameter") +
                " of `" + std::string(site.owner) +
                (checked ? "`." : "`. Not checked yet (E0901)."));
  }
}

// `p.swap(..)` / `Pair<u8, u64>.make(..)` on a method of a generic struct (c5
// slice 3, D476): the signature with the receiver instance's args substituted
// for the template's params, as `Pair<u8, u64>.swap(self: main::Pair<u8, u64>,
// x: u64): ...` (c-generic-methods). The args come from the written `<..>`
// before `.m` or from the receiver local's / field's type.
std::optional<std::string> MethodInstanceNote(
    const Analysis& analysis, const SymbolReference& found,
    const std::function<std::optional<SymbolReference>(size_t)>& resolve) {
  if ((found.kind != SymbolReference::Function &&
       found.kind != SymbolReference::Method) ||
      !analysis.program) {
    return std::nullopt;
  }
  const auto line = found.detail.substr(found.detail.rfind('\n') + 1);
  if (!line.starts_with("fn ")) {
    return std::nullopt;
  }
  // `fn Pair.map<U>(..)` -> `Pair.map` (the method's own generic list is no
  // part of the name).
  auto name = line.substr(3, line.find('(') - 3);
  name = name.substr(0, name.find('<'));
  const Function* method = nullptr;
  for (const auto& unit : analysis.program->units) {
    if (unit->source->m_Path != found.target) {
      continue;
    }
    for (const auto& function : unit->module.functions) {
      if (function.owner_generics > 0 && function.name == name &&
          function.span.m_Start <= found.declaration.m_Start &&
          found.declaration.m_End <= function.span.m_End) {
        method = &function;
      }
    }
  }
  if (!method || method->generics.size() < method->owner_generics) {
    return std::nullopt;
  }
  const auto& tokens = analysis.layout.tokens;
  auto at = std::partition_point(
      tokens.begin(), tokens.end(),
      [&](const Token& t) { return t.span.m_End <= found.span.m_Start; });
  if (at == tokens.end() || at - tokens.begin() < 2 || at[-1].text != ".") {
    return std::nullopt;
  }
  const auto& text = analysis.source->m_Text;
  std::vector<std::string> args;
  if (at[-2].text == ">" || at[-2].text == ">>") {
    int depth = 0;  // walk back to the `<` matching the `>` before `.m`
    for (auto t = at - 2;; --t) {
      depth += t->text == ">"    ? 1
               : t->text == ">>" ? 2
               : t->text == "<"  ? -1
                                 : 0;
      if (depth == 0) {
        args = SplitTypeArgs(text, t->span.m_Start);
        break;
      }
      if (t == tokens.begin() || t->text == ";" || t->text == "{") {
        return std::nullopt;
      }
    }
  } else if (at[-2].kind == Token::kWord) {
    const auto receiver = resolve(at[-2].span.m_Start);
    if (!receiver || (receiver->kind != SymbolReference::Local &&
                      receiver->kind != SymbolReference::Field)) {
      return std::nullopt;
    }
    const auto type_line =
        receiver->detail.substr(receiver->detail.rfind('\n') + 1);
    const auto colon = type_line.find(": ");
    const auto open =
        colon == std::string::npos ? colon : type_line.find('<', colon);
    if (open != std::string::npos) {
      args = SplitTypeArgs(type_line, open);
    }
  }
  if (args.size() != method->owner_generics) {
    return std::nullopt;
  }
  const auto is_word = [](char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
  };
  std::string signature;
  const auto rest = line.substr(line.find('('));
  for (size_t i = 0; i < rest.size();) {
    if (!is_word(rest[i])) {
      signature += rest[i++];
      continue;
    }
    size_t end = i;
    while (end < rest.size() && is_word(rest[end])) {
      ++end;
    }
    const auto word = rest.substr(i, end - i);
    const bool member = i > 0 && (rest[i - 1] == '.' || rest[i - 1] == ':');
    std::string replaced = word;
    for (size_t g = 0; g < method->owner_generics && !member; ++g) {
      if (method->generics[g].name == word) {
        replaced = args[g];
      }
    }
    signature += replaced;
    i = end;
  }
  const auto dot = name.rfind('.');
  std::string owner = name.substr(0, dot) + "<";
  for (size_t g = 0; g < args.size(); ++g) {
    owner += (g ? ", " : "") + args[g];
  }
  return "At this call: `" + owner + ">" + name.substr(dot) + signature + "`";
}

}  // namespace Agni::lsp
