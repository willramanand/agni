#include "lsp/ActionsInternal.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "diagnostic_rules.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Interface.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/name_lookup.h"
#include "source/PackageSpelling.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Token.hpp"

namespace Agni::lsp {

// Match the workspace's LSP SymbolKind to the lookup the checker attempted.
// A bare binding can be a function value as well as a constant.
bool ImportCandidate(const DiagnosticFacts& facts, int kind) {
  if (facts.m_Rule == diagnostic_rules::unknown_type.name) {
    return kind == 23 || kind == 10 ||
           kind == 26;  // struct, enum or type alias
  }
  if (facts.m_Rule == diagnostic_rules::unknown_function.name) {
    return kind == 12;
  }
  if (facts.m_Rule == diagnostic_rules::unknown_constant.name) {
    return kind == 14;
  }
  return facts.m_Rule == diagnostic_rules::unknown_binding.name &&
         (kind == 12 || kind == 14);
}

bool ActionIdentifierChar(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9') || c == '_';
}

bool PlainIdentifier(const std::string& name) {
  return !name.empty() && !(name[0] >= '0' && name[0] <= '9') &&
         std::all_of(name.begin(), name.end(), ActionIdentifierChar);
}

// Bind a requirement's declaration in the caller. A matching short name in
// another module does not make it the same type. Prefer an imported module so
// that a generic parameter on the implementing type cannot shadow the name.
std::string CallerName(const Program& program, const Unit& root,
                       const Unit& home, const std::string& name) {
  if (&home == &root) {
    return name;
  }
  for (const auto& [alias, index] : root.imports) {
    if (index < program.units.size() && program.units[index].get() == &home) {
      auto qualified = alias;
      qualified.append("::").append(name);
      return qualified;
    }
  }
  for (const auto& [alias, symbol] : root.imported_symbols) {
    if (symbol.unit < program.units.size() &&
        program.units[symbol.unit].get() == &home && symbol.name == name) {
      return alias;
    }
  }
  return {};
}

std::string RequirementName(const Program& program, const Unit& root,
                            const Unit& home, const std::string& name) {
  if (const auto found = home.imported_symbols.find(name);
      found != home.imported_symbols.end()) {
    const auto& symbol = found->second;
    if (symbol.unit >= program.units.size()) {
      return {};
    }
    return CallerName(program, root, *program.units[symbol.unit], symbol.name);
  }
  const auto visibility = [&](const auto& items) -> std::optional<bool> {
    for (const auto& item : items) {
      if (item.name == name) {
        return item.public_symbol;
      }
    }
    return std::nullopt;
  };
  const auto& module = home.module;
  auto visible = visibility(module.structures);
  if (!visible) {
    visible = visibility(module.enumerations);
  }
  if (!visible) {
    visible = visibility(module.aliases);
  }
  if (!visible) {
    visible = visibility(module.interfaces);
  }
  if (!visible) {
    visible = visibility(module.constants);
  }
  if (!visible) {
    return name;  // language type or keyword
  }
  return *visible ? CallerName(program, root, home, name) : std::string{};
}

// Read each original token once. Spelling a foreign type as d::T or replacing
// a type parameter with the caller's V must never feed another substitution.
std::optional<std::string> RequirementSignature(
    const Program& program, const Unit& root, const Unit& home,
    const Interface& interface, const ConformanceDecl& conformance,
    const Function& requirement, const std::string& owner) {
  const auto& text = root.source->m_Text;
  const auto& source = *home.source;
  const auto span = requirement.span;
  if (span.m_Start >= span.m_End || span.m_End > source.m_Text.size() ||
      source.m_Text[span.m_End - 1] != ';') {
    return std::nullopt;
  }
  Source signature{source.m_Path,
                   source.m_Text.substr(span.m_Start, span.m_End - span.m_Start - 1),
                   {}};
  std::vector<Token> tokens;
  if (!TryLex(signature, tokens)) {
    return std::nullopt;
  }
  const size_t method = requirement.unsafe_function ? 2 : 1;
  if (tokens.size() <= method + 1 || tokens[method].text != requirement.name ||
      tokens[method + 1].text != "(") {
    return std::nullopt;
  }
  std::string result =
      signature.m_Text.substr(0, tokens[method].span.m_Start) + owner + ".";
  size_t copied = tokens[method].span.m_Start;
  const auto& arguments = conformance.interface_type.args;
  const auto* generics = &conformance.statement_generics;
  if (conformance.owner) {
    const auto index = *conformance.owner;
    generics = conformance.owner_enumeration
                   ? &root.module.enumerations[index].generics
                   : &root.module.structures[index].generics;
  }
  // A generic owner's bare name cannot stand in for its instantiation.
  const std::string self = generics->empty() ? owner : "Self";
  const auto shadowed = [&](const std::string& type) {
    // A method cannot introduce an owner parameter named like the
    // module alias in a qualified path, even when the item name differs.
    const auto head = type.substr(0, type.find("::"));
    return std::ranges::find(*generics, head, &GenericParam::name) !=
           generics->end();
  };
  size_t parameter = 0;
  for (size_t i = method + 2; i + 1 < tokens.size(); ++i) {
    const auto& token = tokens[i];
    if (token.kind != Token::kWord) {
      continue;
    }
    if (parameter < requirement.parameters.size() &&
        requirement.parameters[parameter].span.m_Start ==
            span.m_Start + token.span.m_Start) {
      ++parameter;
      continue;
    }
    const auto& word = token.text;
    if (word == "from" && !requirement.borrow_from.empty() &&
        tokens[i + 1].text == requirement.borrow_from) {
      break;  // the remaining tokens are binding and field names
    }
    if (tokens[i - 1].text == ".") {
      continue;  // the associated name in Self.T is not a parameter
    }
    std::string replacement;
    if (tokens[i + 1].text == "::") {
      std::string prefix = word;
      while (i + 2 < tokens.size() && tokens[i + 1].text == "::") {
        i += 2;
        if (i + 1 < tokens.size() && tokens[i + 1].text == "::") {
          prefix += "." + tokens[i].text;
        }
      }
      if (&home == &root) {
        continue;
      }
      const auto* unit = exact_unit(program, home, prefix);
      if (!unit) {
        return std::nullopt;
      }
      replacement = CallerName(program, root, *unit, tokens[i].text);
      if (shadowed(replacement)) {
        return std::nullopt;
      }
    } else if (word == "Self") {
      if (tokens[i + 1].text == ".") {
        continue;
      }
      replacement = self;
    } else if (auto generic = std::ranges::find(interface.generics, word,
                                                &GenericParam::name);
               generic != interface.generics.end()) {
      const auto index =
          static_cast<size_t>(generic - interface.generics.begin());
      if (arguments && index < arguments->size()) {
        const auto arg = (*arguments)[index].span;
        const auto list = conformance.interface_span;
        if (list.m_Start >= list.m_End || list.m_End > text.size() ||
            arg.m_Start <= list.m_Start || arg.m_End > list.m_End ||
            arg.m_Start >= arg.m_End) {
          return std::nullopt;
        }
        // A final `>>` can be one token. The parser consumes its first
        // angle for the argument while leaving the token for the list.
        const auto end =
            index + 1 == arguments->size() && text[list.m_End - 2] == '>'
                ? list.m_End - 1
                : arg.m_End;
        replacement = text.substr(arg.m_Start, end - arg.m_Start);
      } else if (generic->default_type &&
                 generic->default_type->name == "Self") {
        replacement = self;
      }
    } else if (&home != &root) {
      replacement = RequirementName(program, root, home, word);
      if (shadowed(replacement)) {
        return std::nullopt;
      }
    } else {
      if (shadowed(word)) {
        return std::nullopt;
      }
      continue;
    }
    if (replacement.empty()) {
      return std::nullopt;
    }
    result.append(signature.m_Text, copied, token.span.m_Start - copied);
    result += replacement;
    copied = tokens[i].span.m_End;
  }
  result.append(signature.m_Text, copied);
  return result;
}

const Expr* MatchAt(const Stmt* s, Span span) {
  if (!s) {
    return nullptr;
  }
  for (const auto* e : {s->expr.get(), s->condition.get(), s->place.get()}) {
    if (const auto* found = MatchAt(e, span)) {
      return found;
    }
  }
  for (const auto& child : s->statements) {
    if (const auto* found = MatchAt(child.get(), span)) {
      return found;
    }
  }
  for (const auto* child :
       {s->body.get(), s->otherwise.get(), s->init.get(), s->increment.get()}) {
    if (const auto* found = MatchAt(child, span)) {
      return found;
    }
  }
  return nullptr;
}

// The match expression the diagnostic span names, searched through the function
// bodies.
const Expr* MatchAt(const Expr* e, Span span) {
  if (!e) {
    return nullptr;
  }
  if (e->kind == Expr::Match && e->span.m_Start == span.m_Start &&
      e->span.m_End == span.m_End) {
    return e;
  }
  for (const auto& arg : e->args) {
    if (const auto* found = MatchAt(arg.get(), span)) {
      return found;
    }
  }
  for (const auto& arm : e->arms) {
    if (const auto* found = MatchAt(arm->guard.get(), span)) {
      return found;
    }
    if (const auto* found = MatchAt(arm->expr.get(), span)) {
      return found;
    }
    if (const auto* found = MatchAt(arm->body.get(), span)) {
      return found;
    }
  }
  return nullptr;
}

std::string LineIndent(const std::string& text, size_t at) {
  auto start = at;
  while (start > 0 && text[start - 1] != '\n') {
    --start;
  }
  auto end = start;
  while (end < text.size() && (text[end] == ' ' || text[end] == '\t')) {
    ++end;
  }
  return text.substr(start, end - start);
}

std::string Trimmed(std::string_view text) {
  while (!text.empty() &&
         std::isspace(static_cast<unsigned char>(text.front()))) {
    text.remove_prefix(1);
  }
  while (!text.empty() &&
         std::isspace(static_cast<unsigned char>(text.back()))) {
    text.remove_suffix(1);
  }
  return std::string(text);
}

// True when `keyword` ends at `before` (after skipping whitespace) as a whole
// word.
bool KeywordBefore(const std::string& text, size_t at,
                   std::string_view keyword) {
  while (at > 0 && std::isspace(static_cast<unsigned char>(text[at - 1]))) {
    --at;
  }
  const auto n = keyword.size();
  return at >= n && text.compare(at - n, n, keyword) == 0 &&
         (at == n || !ActionIdentifierChar(text[at - n - 1]));
}

namespace {
std::optional<EnclosingStmt> FindEnclosingStmt(const Stmt* s, Span target,
                                               bool in_unsafe,
                                               const std::string& text);

std::optional<EnclosingStmt> FindEnclosingStmtInExpr(const Expr* e, Span target,
                                                     bool in_unsafe,
                                                     const std::string& text) {
  if (!e) {
    return std::nullopt;
  }
  for (const auto& arg : e->args) {
    if (auto found =
            FindEnclosingStmtInExpr(arg.get(), target, in_unsafe, text)) {
      return found;
    }
  }
  for (const auto& arm : e->arms) {
    if (auto found = FindEnclosingStmtInExpr(arm->guard.get(), target,
                                             in_unsafe, text)) {
      return found;
    }
    if (auto found =
            FindEnclosingStmtInExpr(arm->expr.get(), target, in_unsafe, text)) {
      return found;
    }
    if (auto found =
            FindEnclosingStmt(arm->body.get(), target, in_unsafe, text)) {
      return found;
    }
  }
  return std::nullopt;
}

// Innermost wrappable statement enclosing `target`, skipping synthetic parser
// wrappers.
std::optional<EnclosingStmt> FindEnclosingStmt(const Stmt* s, Span target,
                                               bool in_unsafe,
                                               const std::string& text) {
  if (!s || target.m_Start < s->span.m_Start || target.m_End > s->span.m_End ||
      s->destructure_part || s->destructure_end ||
      (s->kind == Stmt::Binding && s->name.StartsWith('$'))) {
    return std::nullopt;
  }
  const bool next_unsafe = in_unsafe || s->unsafe_block;
  if (s->range_for || s->for_in) {
    if (!s->statements.empty() && s->statements.back() &&
        s->statements.back()->body &&
        !s->statements.back()->body->statements.empty()) {
      const auto* user = s->statements.back()->body->statements.back().get();
      if (auto found = FindEnclosingStmt(user, target, next_unsafe, text)) {
        return found;
      }
    }
    return EnclosingStmt{nullptr, s, next_unsafe};
  }
  if (s->kind == Stmt::Block) {
    for (const auto& child : s->statements) {
      if (auto found =
              FindEnclosingStmt(child.get(), target, next_unsafe, text)) {
        if (found->stmt == child.get()) {
          found->scope_end = s->span.m_End;
        }
        return found;
      }
    }
    return std::nullopt;
  }
  if (s->kind == Stmt::If || s->kind == Stmt::IfLet || s->kind == Stmt::While ||
      s->kind == Stmt::For || s->kind == Stmt::ConstFor) {
    for (const auto* branch : {s->body.get(), s->otherwise.get()}) {
      if (auto found = FindEnclosingStmt(branch, target, next_unsafe, text)) {
        return found;
      }
    }
    return EnclosingStmt{nullptr, s, next_unsafe};
  }
  if (s->kind == Stmt::Match) {
    if (auto found =
            FindEnclosingStmtInExpr(s->expr.get(), target, next_unsafe, text)) {
      return found;
    }
    const bool synthetic_while_if_let =
        s->if_let_pattern && s->span.m_Start + 3 <= text.size() &&
        text.compare(s->span.m_Start, 3, "let") == 0;
    if (synthetic_while_if_let) {
      return std::nullopt;
    }
    return EnclosingStmt{nullptr, s, next_unsafe};
  }
  for (const auto* e : {s->expr.get(), s->condition.get(), s->place.get()}) {
    if (auto found = FindEnclosingStmtInExpr(e, target, next_unsafe, text)) {
      return found;
    }
  }
  const bool tail_expr = s->kind == Stmt::Expression &&
                         (s->span.m_End == 0 || s->span.m_End > text.size() ||
                          text[s->span.m_End - 1] != ';');
  if (tail_expr) {
    return std::nullopt;
  }
  return EnclosingStmt{nullptr, s, next_unsafe};
}
}  // namespace

std::optional<EnclosingStmt> FindStmtInModule(const Module& module, Span target,
                                              const std::string& text) {
  for (const auto& function : module.functions) {
    if (auto found =
            FindEnclosingStmt(function.body.get(), target, false, text)) {
      found->function = &function;
      return found;
    }
  }
  return std::nullopt;
}

std::string AssocConstZero(const Type& t) {
  if (t.form == Type::Named) {
    if (t.name == "bool") {
      return "false";
    }
    if (t.character()) {
      return "'a'";
    }
    if (t.integer()) {
      return "0";
    }
    if (t.floating()) {
      return "0.0";
    }
    if (t.string_view()) {
      return "\"\"";
    }
  }
  return {};
}

// A null constant needs an explicitly optional declaration. The early
// constant pass also needs its element in canonical form. Peel both the
// written and aliased optionals, but never expose a nominal or borrowed type.
std::optional<std::string> OptionalConstant(const Type& type, size_t depth) {
  const Type* scalar = &type;
  while (scalar->form == Type::Optional) {
    ++depth;
    scalar = scalar->element.get();
  }
  if (!depth || scalar->form != Type::Named || scalar->args ||
      !scalar->bits()) {
    return std::nullopt;
  }
  std::string spelling(depth - 1, '(');
  spelling += scalar->name.str() + "?";
  for (size_t i = 1; i < depth; ++i) {
    spelling += ")?";
  }
  return spelling + " = null";
}

// Read a previously checked alias without resolving new types or spending
// the caller's type expansion budget. Check visibility even for optionals.
std::optional<std::string> AssocConstStub(const Program& program,
                                          const Unit& root, const Unit& home,
                                          const Type& type) {
  const Type* element = &type;
  size_t depth = 0;
  while (element->form == Type::Optional) {
    ++depth;
    element = element->element.get();
  }
  const auto& base = *element;
  if (base.form != Type::Named || base.args) {
    return std::nullopt;
  }
  if (const auto literal = AssocConstZero(base); !literal.empty()) {
    if (depth) {
      return OptionalConstant(base, depth);
    }
    return display_type(type) + " = " + literal;
  }
  const Unit* unit = &home;
  auto name = base.name.str();
  if (const auto dot = name.rfind('.'); dot != std::string::npos) {
    unit = exact_unit(program, home, name.substr(0, dot));
    if (!unit) {
      return std::nullopt;
    }
    name.erase(0, dot + 1);
  }
  std::string spelling = &home == &root ? DisplayName(base.name.str()) : "";
  if (const auto symbol = unit->imported_symbols.find(name);
      symbol != unit->imported_symbols.end()) {
    const auto& binding = symbol->second;
    if (binding.kind != Unit::ImportedSymbol::Alias ||
        binding.unit >= program.units.size() ||
        (unit != &home && !binding.reexported)) {
      return std::nullopt;
    }
    if (binding.reexported && spelling.empty()) {
      spelling = CallerName(program, root, *unit, name);
    }
    unit = program.units[binding.unit].get();
    name = binding.name;
  }
  const auto& aliases = unit->module.aliases;
  const auto alias = std::ranges::find(aliases, name, &TypeAlias::name);
  if (alias == aliases.end() || !alias->resolved || alias->poisoned ||
      !alias->generics.empty() || (unit != &root && !alias->public_symbol)) {
    return std::nullopt;
  }
  if (spelling.empty()) {
    spelling = CallerName(program, root, *unit, name);
  }
  if (spelling.empty()) {
    return std::nullopt;
  }
  if (depth || alias->resolved->form == Type::Optional) {
    return OptionalConstant(*alias->resolved, depth);
  }
  const auto literal = AssocConstZero(*alias->resolved);
  if (literal.empty()) {
    return std::nullopt;
  }
  return spelling + " = " + literal;
}

// A failure in the initializer can stop checking before later references
// resolve. Do not move a declaration into a block that hides it from a use.
bool UnsafeWrapHidesBinding(const EnclosingStmt& found,
                            const std::vector<Token>& tokens) {
  const auto& stmt = *found.stmt;
  if (stmt.kind != Stmt::Binding) {
    return false;
  }
  if (found.scope_end <= stmt.span.m_End || tokens.empty()) {
    return true;
  }
  const auto& name = stmt.name.Str();
  auto it = std::partition_point(
      tokens.begin(), tokens.end(),
      [&](const Token& t) { return t.span.m_Start < stmt.span.m_End; });
  for (; it != tokens.end() && it->span.m_Start < found.scope_end; ++it) {
    if ((it->kind == Token::kWord && it->text == name) ||
        (it->kind == Token::kText && it->text.find('{') != std::string::npos &&
         it->text.find(name) != std::string::npos)) {
      return true;
    }
  }
  return false;
}

std::vector<std::pair<Span, std::string>> UnsafeWrapEdits(
    const std::string& text, Span stmt_span) {
  const std::string_view stmt(text.data() + stmt_span.m_Start,
                              stmt_span.m_End - stmt_span.m_Start);
  if (stmt.find('\n') == std::string_view::npos) {
    return {{Span{stmt_span.m_Start, stmt_span.m_Start}, "unsafe { "},
            {Span{stmt_span.m_End, stmt_span.m_End}, " }"}};
  }
  const auto indent = LineIndent(text, stmt_span.m_Start);
  const std::string newline =
      stmt.find("\r\n") == std::string_view::npos ? "\n" : "\r\n";
  std::vector<std::pair<Span, std::string>> edits;
  edits.push_back({Span{stmt_span.m_Start, stmt_span.m_Start},
                   "unsafe {" + newline + indent + "    "});
  for (size_t i = stmt_span.m_Start; i < stmt_span.m_End; ++i) {
    if (text[i] == '\n') {
      const size_t next = i + 1;
      if (next < stmt_span.m_End && text[next] != '\n' && text[next] != '\r') {
        edits.push_back({Span{next, next}, "    "});
      }
    }
  }
  edits.push_back({Span{stmt_span.m_End, stmt_span.m_End}, newline + indent + "}"});
  return edits;
}

}  // namespace Agni::lsp
