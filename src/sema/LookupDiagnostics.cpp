#include "sema/LookupDiagnostics.hpp"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "diagnostic_rules.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "import_insertion.hpp"
#include "diagnostics/Recovery.hpp"
#include "language/LangItems.hpp"
#include "model/Ast.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/WorkerContext.hpp"
#include "sema/Context.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "syntax/PathSpans.hpp"

namespace Agni {

namespace {
// AX (D-C250): a type name other languages use -> a note naming the Agni
// spelling, or null.
const char* ForeignTypeNote(std::string_view name) {
  if (name == "Vec") {
    return "Agni's growable list is `std::collection::ArrayList<T>` "
           "(`ArrayList<T>.new()`)";
  }
  if (name == "str" || name == "String") {
    return "text views are `StringView`; owned text is `std::string::String` "
           "(import it)";
  }
  if (name == "Box") {
    return "an owning heap pointer is `own T`, made with `new T { .. }`";
  }
  if (name == "Option") {
    return "an optional is `T?`: `null`, `v ?? fallback`, `if let x = v { .. "
           "}`";
  }
  return nullptr;
}
// Suggest the public facade, so callers need not depend on its internal
// modules.
std::string_view ImportFacade(std::string_view name, bool type) {
  if (type && (name == "ArrayList" || name == "Map" || name == "Set" ||
               name == "OrderedMap" || name == "OrderedSet" ||
               name == "InlineList" || name == "SmallList")) {
    return "std::collection";
  }
  if (type && StringImportName(name)) {
    return "std::string";
  }
  // Layout queries work without imports. Only suggest a facade for a direct
  // zeroed<T>() call; a builtin cannot be taken as a function value.
  return !type && name == "zeroed" ? "std::memory" : "";
}
std::optional<ReviewedFix> FacadeImport(Program& program, const Unit& unit,
                                        const std::string& name,
                                        std::string_view facade, Span span) {
  const auto& source = *unit.m_Source;
  if (!program.m_CheckIndex || !can_import_name(unit, name)) {
    return std::nullopt;
  }
  std::string path(facade);
  path += "::" + name;
  size_t last = 0;
  for (const auto& item : unit.m_Module.m_Imports) {
    if (item.m_Alias == name ||
        (item.m_Path.starts_with("std.") && item.m_Path.ends_with("." + name))) {
      return std::nullopt;
    }
    last = std::max(last, item.m_Span.m_End);
  }
  const auto where = import_position(source.m_Text, last);
  if (where.top || where.at > span.m_Start) {
    return std::nullopt;
  }
  return ReviewedFix{
      "Import " + path,
      source.m_Path,
      program.m_CheckIndex->EditHash(source),
      {{{where.at, where.at}, where.line("import " + path + ';')}}};
}

}  // namespace
// The editor searches for workspace candidates by this name, independently
// of whether the compiler knows a standard library facade for it.
Diagnostic MissingName(const Source& source, diagnostic_rules::Rule rule,
                       const std::string& name, Span span, std::string message,
                       std::string operation) {
  auto diagnostic = diagnostic_rules::error(
      source, rule, span, std::move(message), std::move(operation),
      "Check the spelling and scope of this name. Import a public declaration "
      "before using it.");
  auto& facts = *diagnostic.m_Facts;
  facts.m_Place = name;
  if (const auto path = ModuleDeclarationPath(source.m_Text); !path.empty()) {
    facts.m_Origin.push_back(
        {"scope", source.Locate({path.front().m_Start, path.back().m_End}),
         "this module sets the scope for imports"});
  }
  return diagnostic;
}
// Type annotations may carry only the enclosing parameter's span. The first
// argument anchors the written name, even for nested or qualified types.
Span GenericNameSpan(const Source& source, const std::string& path,
                     const TypeArguments& args, Span fallback) {
  if (args.empty() || args.front().m_Resolved) {
    return fallback;
  }
  const auto before = args.front().m_Span.m_Start;
  const auto name = path.substr(path.rfind('.') + 1);
  auto at = IdentifierBefore(source.m_Text, before, '<');
  if (!at.m_End || source.m_Text.compare(at.m_Start, at.m_End - at.m_Start, name) != 0) {
    // Comments between the name and the argument can interrupt the backwards
    // scan.
    at = IdentifierSpan(source.m_Text, {fallback.m_Start, before}, name);
  }
  return at.m_End ? at : fallback;
}
std::string GenericPath(const Expr& e) {
  return e.m_TypeArgsOnType ? e.m_Text.substr(0, e.m_Text.rfind('.')) : e.m_Text;
}
Span GenericNameSpan(const Source& source, const Expr& e) {
  return GenericNameSpan(source, GenericPath(e), *e.m_TypeArgs, e.m_Span);
}
// After lookup fails, spelling can suggest an import but cannot establish a
// lang item.
bool StringImportName(std::string_view name) {
  return name == "String" ||
         name == LangItemSpec(LangItem::StringView).Name();
}
void FailLookup(Program& program, Unit& unit, const std::string& name,
                Span span, MissingLookup lookup, const std::string& written) {
  Source* source_ptr = ActiveUnitSource(unit);
  if (!source_ptr) {
    return;
  }
  auto& source = *source_ptr;
  const bool type = lookup == MissingLookup::kType;
  const auto facade = lookup == MissingLookup::kFunction
                          ? std::string_view{}
                          : ImportFacade(name, type);
  std::string message = type ? "unknown type '" : "unknown function '";
  message += name + "'";
  if (!facade.empty()) {
    message +=
        ": import it with `import " + std::string(facade) + "::" + name + ";`";
    if (name == LangItemSpec(LangItem::StringView).Name()) {
      message += " (string literals need no import)";
    }
  }
  auto diagnostic =
      MissingName(source,
                  type ? diagnostic_rules::unknown_type
                       : diagnostic_rules::unknown_function,
                  written.empty() ? name : written, span, std::move(message),
                  type ? "resolve-type" : "resolve-function");
  if (type && facade.empty()) {
    if (const char* note = ForeignTypeNote(name)) {
      diagnostic.m_Related.push_back({source.Locate(span), note});
    }
  }
  if (!facade.empty() && (written.empty() || written == name)) {
    if (auto fix = FacadeImport(program, unit, name, facade, span)) {
      diagnostic.m_Facts->m_Reviews.push_back(std::move(*fix));
    }
  }
  RecordThreadStop(source, std::move(diagnostic));
}

}  // namespace Agni
