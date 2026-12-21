#include "doc/Check.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "doc/DocComment.hpp"
#include "doc/Model.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "source/Span.hpp"
#include "syntax/Lexer.hpp"

namespace Agni::doc {
namespace {

constexpr std::array<std::string_view, 8> kNownTags{
    "param",   "returns", "fails", "panics",
    "example", "see",     "since", "deprecated"};

bool IsVersion(const std::string& text) {
  // Dotted decimal: `0.4`, `1.2.3`.
  if (text.empty() || text.front() == '.' || text.back() == '.') {
    return false;
  }
  for (size_t i = 0; i < text.size(); ++i) {
    char c = text[i];
    if (c == '.' ? text[i + 1] == '.' : (c < '0' || c > '9')) {
      return false;
    }
  }
  return true;
}

// An `@example` runs only through its first ```agni fence (doc_examples): a
// line starting with three backticks whose info string is `agni` or `agni
// attrs`.
bool HasCruxFence(std::string_view text) {
  for (size_t pos = 0; pos <= text.size();) {
    const size_t end = std::min(text.find('\n', pos), text.size());
    const auto line = text.substr(pos, end - pos);
    pos = end + 1;
    if (AgniInfo(FenceInfo(line))) {
      return true;
    }
  }
  return false;
}

struct Checker {
  Program& program;
  const Source& source;
  std::vector<Diagnostic>& out;

  void Report(std::string code, std::string message, Span span) {
    Diagnostic diagnostic{std::move(code), std::move(message), span,
                          source.Locate(span)};
    out.push_back(std::move(diagnostic));
  }

  void Missing(bool is_public, Span doc, Span at, const std::string& kind,
               const std::string& name) {
    if (is_public && doc.m_End == 0) {
      Report("W0700", "missing docs on pub " + kind + " '" + name + "'", at);
    }
  }

  // Tags every item may carry; returns false for a tag only functions take
  // (handled by the caller), true when handled here.
  bool CommonTag(const DocTag& tag) {
    if (std::ranges::find(kNownTags, tag.name) == kNownTags.end()) {
      Report("W0707", "unknown doc tag '@" + tag.name + "'", tag.span);
      return true;
    }
    if (tag.name == "since") {
      auto version = tag.text.substr(0, tag.text.find_first_of(" \t\n"));
      if (!IsVersion(version)) {
        Report("W0709", "@since takes a dotted version (like 0.4)", tag.span);
      }
      return true;
    }
    if (tag.name == "example" && !HasCruxFence(tag.text)) {
      Report("W0711", "@example has no ```agni fence (it is not run)",
             tag.span);
    }
    return tag.name != "param" && tag.name != "returns" && tag.name != "fails";
  }

  // Non-function items: `@param` / `@returns` / `@fails` name nothing there.
  void Item(Span doc) {
    if (doc.m_End == 0) {
      return;
    }
    for (const auto& tag : ParseDocComment(source.m_Text, doc).tags) {
      if (CommonTag(tag)) {
        continue;
      }
      if (tag.name == "param") {
        Report("E0702",
               "@param '" + tag.argument + "' on an item without parameters",
               tag.span);
      } else if (tag.name == "returns") {
        Report("W0703", "@returns on an item that returns nothing", tag.span);
      } else {
        Report("E0704", "@fails on an item without 'fails'", tag.span);
      }
    }
  }

  const Enumeration* ErrorEnum(const Type& error,
                               const std::string& module_name) const {
    // Keys are `module.Name` (checker.cpp enumeration table): qualified first,
    // so a local enum wins over a same-named one elsewhere; bare = an
    // already-qualified type name.
    for (const auto& name :
         {module_name + "." + error.m_Name.Str(), error.m_Name.Str()}) {
      if (auto found = program.m_Enumerations->find(name);
          found != program.m_Enumerations->end()) {
        return found->second;
      }
    }
    return nullptr;
  }

  // A group is shorthand for one tag per listed case. Account for every member
  // individually so adding a variant still produces a missing-case diagnostic.
  void FailureCases(const DocTag& tag, const Enumeration& errors,
                    std::set<std::string, std::less<>>& covered) {
    if (tag.argument.find(',') != std::string::npos &&
        tag.text.find_first_not_of(" \t\r\n") == std::string::npos) {
      Report("E0704", "grouped @fails cases require a shared explanation",
             tag.span);
    }
    size_t start = 0;
    while (true) {
      const auto comma = tag.argument.find(',', start);
      const auto name = tag.argument.substr(start, comma - start);
      const bool known =
          std::any_of(errors.m_Variants.begin(), errors.m_Variants.end(),
                      [&](const Variant& v) { return v.m_Name == name; });
      if (!known) {
        Report("E0704",
               "@fails '" + name + "' is not a case of '" + errors.m_Name + "'",
               tag.span);
      } else if (!covered.insert(name).second) {
        Report("E0704", "@fails '" + name + "' repeated", tag.span);
      }
      if (comma == std::string::npos) {
        break;
      }
      start = comma + 1;
    }
  }

  void Function(const Function& function, const std::string& module_name) {
    if (function.m_Doc.m_End == 0) {
      return;
    }
    auto comment = ParseDocComment(source.m_Text, function.m_Doc);
    const bool fallible = function.m_Result.m_Form == Type::Form::Result;
    const Type& value = fallible && function.m_Result.m_Element
                            ? *function.m_Result.m_Element
                            : function.m_Result;
    const bool unit = value.m_Form == Type::Form::Named && value.m_Name == "void";
    const Enumeration* errors =
        fallible && function.m_Result.m_Error
            ? ErrorEnum(*function.m_Result.m_Error, module_name)
            : nullptr;
    std::set<std::string, std::less<>> params, variants;
    size_t unnamed_fails = 0;
    for (const auto& tag : comment.tags) {
      if (CommonTag(tag)) {
        continue;
      }
      if (tag.name == "param") {
        bool known =
            tag.argument != "self" &&
            std::any_of(
                function.m_Parameters.begin(), function.m_Parameters.end(),
                [&](const Parameter& p) { return p.m_Name == tag.argument; });
        if (!known) {
          Report("E0702", "@param '" + tag.argument + "' names no parameter",
                 tag.span);
        } else if (!params.insert(tag.argument).second) {
          Report("E0702", "@param '" + tag.argument + "' repeated", tag.span);
        }
      } else if (tag.name == "returns") {
        if (unit) {
          Report("W0703", "@returns on a function that returns nothing",
                 tag.span);
        }
      } else if (!fallible) {
        Report("E0704", "@fails on a function without 'fails'", tag.span);
      } else if (errors) {
        FailureCases(tag, *errors, variants);
      } else if (++unnamed_fails > 1) {
        // Non-enum error type: one unnamed `@fails text` (D313, D316).
        Report("E0704",
               "@fails repeated (the error type is not an enum: one @fails)",
               tag.span);
      }
    }
    Span at{function.m_Doc.m_Start, function.m_Doc.m_Start + 3};
    if (errors) {
      for (const auto& variant : errors->m_Variants) {
        if (!variants.contains(variant.m_Name)) {
          Report("W0706", "'fails' case '" + variant.m_Name + "' has no @fails",
                 at);
        }
      }
    } else if (fallible && unnamed_fails == 0) {
      Report("W0706", "'fails' has no @fails", at);
    }
  }

  void Unit(Unit& unit) {
    const auto& module = unit.m_Module;
    for (const auto& function : module.m_Functions) {
      if (function.m_Test) {
        continue;  // L3: tests are not API
      }
      if (function.m_DestructorTarget.empty()) {
        Missing(function.m_PublicSymbol, function.m_Doc, function.m_Span, "fn",
                function.m_Name);
      }
      this->Function(function, module.m_Name);
    }
    for (const auto& constant : module.m_Constants) {
      Missing(constant.m_PublicSymbol, constant.m_Doc, constant.m_Span, "const",
              constant.m_Name);
      Item(constant.m_Doc);
    }
    for (const auto& alias : module.m_Aliases) {
      Missing(alias.m_PublicSymbol, alias.m_Doc, alias.m_Span, "type", alias.m_Name);
      Item(alias.m_Doc);
    }
    for (const auto& global : module.m_Globals) {
      Missing(global.m_PublicSymbol, global.m_Doc, global.m_Span, "global",
              global.m_Name);
      Item(global.m_Doc);
    }
    for (const auto& structure : module.m_Structures) {
      Missing(structure.m_PublicSymbol, structure.m_Doc, structure.m_Span, "struct",
              structure.m_Name);
      Item(structure.m_Doc);
      for (const auto& field : structure.m_Fields) {
        Missing(structure.m_PublicSymbol && field.m_PublicSymbol, field.m_Doc,
                field.m_Span, "field", structure.m_Name + "." + field.m_Name);
        Item(field.m_Doc);
      }
    }
    for (const auto& enumeration : module.m_Enumerations) {
      Missing(enumeration.m_PublicSymbol, enumeration.m_Doc, enumeration.m_Span,
              "enum", enumeration.m_Name);
      Item(enumeration.m_Doc);
      for (const auto& variant : enumeration.m_Variants) {
        Item(variant.m_Doc);  // variants: no W0700 (D317)
        for (const auto& field : variant.m_Fields) {
          Item(field.m_Doc);
        }
      }
    }
    for (const auto& interface : module.m_Interfaces) {
      Item(interface.m_Doc);  // no W0700 yet: std has undocumented pub interfaces
      for (const auto& requirement : interface.m_Requirements) {
        Function(requirement, module.m_Name);
      }
      for (const auto& type : interface.m_Types) {
        Item(type.m_Doc);
      }
    }
  }
};

bool Inactive(const Unit& unit, Span block) {
  const std::string& text = unit.m_Source->m_Text;
  return std::any_of(
      unit.m_InactiveSpans.begin(), unit.m_InactiveSpans.end(), [&](Span span) {
        bool inside = block.m_Start >= span.m_Start && block.m_End <= span.m_End;
        if (inside || block.m_End > span.m_Start || span.m_Start > text.size()) {
          return inside;
        }
        // Directly above: only blanks and at most one newline before the (maybe
        // indented) item.
        auto gap =
            std::string_view(text).substr(block.m_End, span.m_Start - block.m_End);
        return gap.find_first_not_of(" \t\r\n") == std::string_view::npos &&
               std::count(gap.begin(), gap.end(), '\n') <= 1;
      });
}

// E0705 (D308: all code): every `{@link}` / `@see` of the unit's blocks
// resolves in its module.
void Links(const Program& program, size_t index, std::vector<Diagnostic>& out) {
  const Unit& unit = *program.m_Units[index];
  const Module& module = unit.m_Module;
  std::vector<Span> docs{module.m_Doc};
  auto add = [&](const auto& items) {
    for (const auto& item : items) {
      docs.push_back(item.m_Doc);
    }
  };
  add(module.m_Functions);
  add(module.m_Constants);
  add(module.m_Aliases);
  add(module.m_Globals);
  add(module.m_Structures);
  add(module.m_Enumerations);
  for (const auto& structure : module.m_Structures) {
    add(structure.m_Fields);
  }
  for (const auto& enumeration : module.m_Enumerations) {
    add(enumeration.m_Variants);
    for (const auto& variant : enumeration.m_Variants) {
      add(variant.m_Fields);
    }
  }
  for (Span doc : docs) {
    if (doc.m_End == 0) {
      continue;
    }
    for (const auto& link : DocLinks(unit.m_Source->m_Text, doc)) {
      if (!ResolveLink(program, index, link.path)) {
        out.push_back(
            {"E0705",
             link.path.empty()
                 ? std::string("empty doc link")
                 : "doc link '" + link.path + "' names nothing in module scope",
             link.span, unit.m_Source->Locate(link.span)});
      }
    }
  }
}

// A unit of the std tree (history.md#crux-doc "Tags": missing docs, unknown
// tags, raw HTML are errors there). D332: keyed on where the source lives
// (inside `root`, the real std tree), never on the module name, so a package
// naming its own module `std::x` keeps plain warnings.
bool IsStd(const std::filesystem::path& root, const std::string& source_path) {
  if (root.empty()) {
    return false;
  }
  std::error_code error;
  const auto base = std::filesystem::weakly_canonical(root, error);
  if (error) {
    return false;
  }
  const auto file = std::filesystem::weakly_canonical(source_path, error);
  if (error) {
    return false;
  }
  const auto relative = file.lexically_relative(base);
  return !relative.empty() && *relative.begin() != "..";
}

// D331: a promoted check keeps its number and takes the `E` letter (`W0700` ->
// `E0700`), so the error channel, exit code and `checks.docs` follow the
// existing code-letter rule.
void PromoteStd(std::vector<Diagnostic>& out, size_t first) {
  for (size_t i = first; i < out.size(); ++i) {
    // The raw HTML / image check joins once it is reported
    // (history.md#hardening-debt).
    auto& code = out[i].m_Code;
    if (code == "W0700" || code == "W0707") {
      code = code == "W0700" ? "E0700" : "E0707";
      out[i].m_Message += " (an error in std)";
    }
  }
}

}  // namespace

std::vector<Diagnostic> CheckDocs(Program& program,
                                  const std::filesystem::path& std_root,
                                  const Source* only) {
  std::vector<Diagnostic> out;
  if (program.m_Units.empty()) {
    return out;
  }
  const auto& package = program.m_Units[0]->m_PackageId;
  for (auto& unit : program.m_Units) {
    if (unit->m_PackageId != package || (only && unit->m_Source != only)) {
      continue;
    }
    const size_t first = out.size();
    std::vector<Trivia> trivia;
    std::vector<Token> tokens;
    if (!TryLex(*unit->m_Source, tokens, &trivia)) {
      continue;
    }
    for (auto& orphan :
         AttachDocComments(*unit->m_Source, tokens, trivia, unit->m_Module)) {
      // A block above an item `@target` dropped is not an orphan.
      if (!Inactive(*unit, orphan.m_Span)) {
        out.push_back(std::move(orphan));
      }
    }
    Checker{program, *unit->m_Source, out}.Unit(*unit);
    Links(program, static_cast<size_t>(&unit - program.m_Units.data()), out);
    // Source order within the unit (orphans, item checks and links are found in
    // separate passes).
    std::stable_sort(out.begin() + static_cast<std::ptrdiff_t>(first),
                     out.end(), [](const Diagnostic& a, const Diagnostic& b) {
                       return a.m_Span.m_Start < b.m_Span.m_Start;
                     });
    if (IsStd(std_root, unit->m_Source->m_Path)) {
      PromoteStd(out, first);
    }
  }
  return out;
}

namespace {

bool IsAllocatorBoundName(std::string_view text) {
  size_t pos = 0;
  while (pos <= text.size()) {
    size_t next = text.find('+', pos);
    if (next == std::string_view::npos) {
      next = text.size();
    }
    auto part = text.substr(pos, next - pos);
    while (!part.empty() &&
           std::isspace(static_cast<unsigned char>(part.front()))) {
      part.remove_prefix(1);
    }
    while (!part.empty() &&
           std::isspace(static_cast<unsigned char>(part.back()))) {
      part.remove_suffix(1);
    }
    if (part == "Allocator" || part == "std::memory::Allocator" ||
        part == "std.memory.Allocator" || part.ends_with("::Allocator") ||
        part.ends_with(".Allocator")) {
      return true;
    }
    pos = next + 1;
  }
  return false;
}

bool GenericParamIsAllocator(const GenericParam& gp) {
  for (const auto& iface : gp.m_Interfaces) {
    if (iface.second && (iface.second->m_Name == "Allocator" ||
                         iface.second->m_Name.ends_with(".Allocator") ||
                         iface.second->m_Name.ends_with("::Allocator"))) {
      return true;
    }
  }
  for (const auto& bound : gp.m_Bounds) {
    if (IsAllocatorBoundName(bound)) {
      return true;
    }
  }
  return false;
}

bool IsAllocatorType(const Function& fn, const Type& raw) {
  const Type* cur = &raw;
  while (cur && (cur->Reference() || cur->m_Form == Type::Form::Optional ||
                 cur->m_Form == Type::Form::Owner)) {
    cur = cur->m_Element.get();
  }
  if (!cur) {
    return false;
  }
  if (cur->m_Form == Type::Form::Named) {
    const auto name = cur->m_Name.Str();
    if (name == "AllocRef" || name == "std.memory.alloc_ref.AllocRef" ||
        name == "Allocator" || name == "std.memory.Allocator" ||
        name.ends_with("Allocator")) {
      return true;
    }
  }
  if (cur->m_Form == Type::Form::Parameter || cur->m_Form == Type::Form::Named) {
    const auto param_name = cur->m_Name.Str();
    for (const auto& gp : fn.m_Generics) {
      if (gp.m_Name == param_name && GenericParamIsAllocator(gp)) {
        return true;
      }
    }
    for (const auto& gp : fn.m_OwnerBounds) {
      if (gp.m_Name == param_name && GenericParamIsAllocator(gp)) {
        return true;
      }
    }
  }
  if (cur->m_Args) {
    for (const auto& arg : *cur->m_Args) {
      if (!arg.m_Value && IsAllocatorType(fn, arg.m_Type)) {
        return true;
      }
    }
  }
  return false;
}

bool HasAllocatorParam(const Function& fn) {
  if (std::any_of(
          fn.m_Parameters.begin(), fn.m_Parameters.end(),
          [&](const Parameter& p) { return IsAllocatorType(fn, p.m_Type); })) {
    return true;
  }
  for (size_t i = fn.m_OwnerGenerics; i < fn.m_Generics.size(); ++i) {
    if (GenericParamIsAllocator(fn.m_Generics[i])) {
      return true;
    }
  }
  return false;
}

bool IsConstructorName(std::string_view full_name) {
  const size_t dot = full_name.rfind('.');
  if (dot == std::string_view::npos) {
    return false;
  }
  const auto member = full_name.substr(dot + 1);
  if (member == "new" || member == "default" || member == "empty" ||
      member == "create" || member == "make" || member == "build" ||
      member == "init") {
    return true;
  }
  return (member == "from" || member.starts_with("from_")) &&
         member.find("_in") == std::string_view::npos;
}

}  // namespace

std::vector<Diagnostic> CheckConventions(
    const Program& program, const std::filesystem::path& /*std_root*/) {
  std::vector<Diagnostic> out;
  if (program.m_Units.empty()) {
    return out;
  }
  ContractIndex contracts = BuildContractIndex(program);
  const auto& package = program.m_Units[0]->m_PackageId;
  const bool entry_is_std = program.m_Units[0]->m_ShippedStd;
  for (const auto& unit : program.m_Units) {
    if (!unit || unit->m_PackageId != package ||
        (unit->m_ShippedStd && !entry_is_std)) {
      continue;
    }
    for (const auto& fn : unit->m_Module.m_Functions) {
      if (fn.m_Test || !fn.m_DestructorTarget.empty() || fn.m_Closure ||
          fn.m_Instance || fn.m_Placeholder || fn.m_Receiver) {
        continue;
      }
      if (!IsConstructorName(fn.m_Name) || HasAllocatorParam(fn)) {
        continue;
      }
      const auto card = DeriveContract(program, *unit, fn, &contracts);
      if (card.alloc != ContractLevel::kNo) {
        const auto loc = unit->m_Source->Locate(fn.m_Span);
        out.push_back(Diagnostic{
            "LD040",
            unit->m_Source->m_Path + ":" + std::to_string(loc.m_Start.first) + ":" +
                std::to_string(loc.m_Start.second) +
                ": hidden heap allocation in constructor '" + fn.m_Name +
                "' (alloc=" + std::string(ContractLevelName(card.alloc)) +
                "): `T.new()` should not hide allocation; use explicit `new "
                "T`, pass an "
                "`AllocRef`/`Allocator` parameter (`_in`), or initialize "
                "without "
                "allocating",
            fn.m_Span, loc});
      }
    }
  }
  std::stable_sort(out.begin(), out.end(),
                   [](const Diagnostic& a, const Diagnostic& b) {
                     const size_t la = a.m_Location ? a.m_Location->m_Start.first : 0;
                     const size_t lb = b.m_Location ? b.m_Location->m_Start.first : 0;
                     if (la != lb) {
                       return la < lb;
                     }
                     return a.m_Span.m_Start < b.m_Span.m_Start;
                   });
  return out;
}

}  // namespace Agni::doc
