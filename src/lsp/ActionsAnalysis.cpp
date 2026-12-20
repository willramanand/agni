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
#include "sema/NameLookup.hpp"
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
  for (const auto& [alias, index] : root.m_Imports) {
    if (index < program.m_Units.size() && program.m_Units[index].get() == &home) {
      auto qualified = alias;
      qualified.append("::").append(name);
      return qualified;
    }
  }
  for (const auto& [alias, symbol] : root.m_ImportedSymbols) {
    if (symbol.m_Unit < program.m_Units.size() &&
        program.m_Units[symbol.m_Unit].get() == &home && symbol.m_Name == name) {
      return alias;
    }
  }
  return {};
}

std::string RequirementName(const Program& program, const Unit& root,
                            const Unit& home, const std::string& name) {
  if (const auto found = home.m_ImportedSymbols.find(name);
      found != home.m_ImportedSymbols.end()) {
    const auto& symbol = found->second;
    if (symbol.m_Unit >= program.m_Units.size()) {
      return {};
    }
    return CallerName(program, root, *program.m_Units[symbol.m_Unit], symbol.m_Name);
  }
  const auto visibility = [&](const auto& items) -> std::optional<bool> {
    for (const auto& item : items) {
      if (item.m_Name == name) {
        return item.m_PublicSymbol;
      }
    }
    return std::nullopt;
  };
  const auto& module = home.m_Module;
  auto visible = visibility(module.m_Structures);
  if (!visible) {
    visible = visibility(module.m_Enumerations);
  }
  if (!visible) {
    visible = visibility(module.m_Aliases);
  }
  if (!visible) {
    visible = visibility(module.m_Interfaces);
  }
  if (!visible) {
    visible = visibility(module.m_Constants);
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
  const auto& text = root.m_Source->m_Text;
  const auto& source = *home.m_Source;
  const auto span = requirement.m_Span;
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
  const size_t method = requirement.m_UnsafeFunction ? 2 : 1;
  if (tokens.size() <= method + 1 || tokens[method].m_Text != requirement.m_Name ||
      tokens[method + 1].m_Text != "(") {
    return std::nullopt;
  }
  std::string result =
      signature.m_Text.substr(0, tokens[method].m_Span.m_Start) + owner + ".";
  size_t copied = tokens[method].m_Span.m_Start;
  const auto& arguments = conformance.m_InterfaceType.m_Args;
  const auto* generics = &conformance.m_StatementGenerics;
  if (conformance.m_Owner) {
    const auto index = *conformance.m_Owner;
    generics = conformance.m_OwnerEnumeration
                   ? &root.m_Module.m_Enumerations[index].m_Generics
                   : &root.m_Module.m_Structures[index].m_Generics;
  }
  // A generic owner's bare name cannot stand in for its instantiation.
  const std::string self = generics->empty() ? owner : "Self";
  const auto shadowed = [&](const std::string& type) {
    // A method cannot introduce an owner parameter named like the
    // module alias in a qualified path, even when the item name differs.
    const auto head = type.substr(0, type.find("::"));
    return std::ranges::find(*generics, head, &GenericParam::m_Name) !=
           generics->end();
  };
  size_t parameter = 0;
  for (size_t i = method + 2; i + 1 < tokens.size(); ++i) {
    const auto& token = tokens[i];
    if (token.m_Kind != Token::Kind::Word) {
      continue;
    }
    if (parameter < requirement.m_Parameters.size() &&
        requirement.m_Parameters[parameter].m_Span.m_Start ==
            span.m_Start + token.m_Span.m_Start) {
      ++parameter;
      continue;
    }
    const auto& word = token.m_Text;
    if (word == "from" && !requirement.m_BorrowFrom.empty() &&
        tokens[i + 1].m_Text == requirement.m_BorrowFrom) {
      break;  // the remaining tokens are binding and field names
    }
    if (tokens[i - 1].m_Text == ".") {
      continue;  // the associated name in Self.T is not a parameter
    }
    std::string replacement;
    if (tokens[i + 1].m_Text == "::") {
      std::string prefix = word;
      while (i + 2 < tokens.size() && tokens[i + 1].m_Text == "::") {
        i += 2;
        if (i + 1 < tokens.size() && tokens[i + 1].m_Text == "::") {
          prefix += "." + tokens[i].m_Text;
        }
      }
      if (&home == &root) {
        continue;
      }
      const auto* unit = exact_unit(program, home, prefix);
      if (!unit) {
        return std::nullopt;
      }
      replacement = CallerName(program, root, *unit, tokens[i].m_Text);
      if (shadowed(replacement)) {
        return std::nullopt;
      }
    } else if (word == "Self") {
      if (tokens[i + 1].m_Text == ".") {
        continue;
      }
      replacement = self;
    } else if (auto generic = std::ranges::find(interface.m_Generics, word,
                                                &GenericParam::m_Name);
               generic != interface.m_Generics.end()) {
      const auto index =
          static_cast<size_t>(generic - interface.m_Generics.begin());
      if (arguments && index < arguments->size()) {
        const auto arg = (*arguments)[index].m_Span;
        const auto list = conformance.m_InterfaceSpan;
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
      } else if (generic->m_DefaultType &&
                 generic->m_DefaultType->m_Name == "Self") {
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
    result.append(signature.m_Text, copied, token.m_Span.m_Start - copied);
    result += replacement;
    copied = tokens[i].m_Span.m_End;
  }
  result.append(signature.m_Text, copied);
  return result;
}

const Expr* MatchAt(const Stmt* s, Span span) {
  if (!s) {
    return nullptr;
  }
  for (const auto* e : {s->m_Expr.Get(), s->m_Condition.Get(), s->m_Place.Get()}) {
    if (const auto* found = MatchAt(e, span)) {
      return found;
    }
  }
  for (const auto& child : s->m_Statements) {
    if (const auto* found = MatchAt(child.Get(), span)) {
      return found;
    }
  }
  for (const auto* child :
       {s->m_Body.Get(), s->m_Otherwise.Get(), s->m_Init.Get(), s->m_Increment.Get()}) {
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
  if (e->m_Kind == Expr::Kind::Match && e->m_Span.m_Start == span.m_Start &&
      e->m_Span.m_End == span.m_End) {
    return e;
  }
  for (const auto& arg : e->m_Args) {
    if (const auto* found = MatchAt(arg.Get(), span)) {
      return found;
    }
  }
  for (const auto& arm : e->m_Arms) {
    if (const auto* found = MatchAt(arm->m_Guard.Get(), span)) {
      return found;
    }
    if (const auto* found = MatchAt(arm->m_Expr.Get(), span)) {
      return found;
    }
    if (const auto* found = MatchAt(arm->m_Body.Get(), span)) {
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
  for (const auto& arg : e->m_Args) {
    if (auto found =
            FindEnclosingStmtInExpr(arg.Get(), target, in_unsafe, text)) {
      return found;
    }
  }
  for (const auto& arm : e->m_Arms) {
    if (auto found = FindEnclosingStmtInExpr(arm->m_Guard.Get(), target,
                                             in_unsafe, text)) {
      return found;
    }
    if (auto found =
            FindEnclosingStmtInExpr(arm->m_Expr.Get(), target, in_unsafe, text)) {
      return found;
    }
    if (auto found =
            FindEnclosingStmt(arm->m_Body.Get(), target, in_unsafe, text)) {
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
  if (!s || target.m_Start < s->m_Span.m_Start || target.m_End > s->m_Span.m_End ||
      s->m_DestructurePart || s->m_DestructureEnd ||
      (s->m_Kind == Stmt::Kind::Binding && s->m_Name.StartsWith('$'))) {
    return std::nullopt;
  }
  const bool next_unsafe = in_unsafe || s->m_UnsafeBlock;
  if (s->m_RangeFor || s->m_ForIn) {
    if (!s->m_Statements.empty() && s->m_Statements.back() &&
        s->m_Statements.back()->m_Body &&
        !s->m_Statements.back()->m_Body->m_Statements.empty()) {
      const auto* user = s->m_Statements.back()->m_Body->m_Statements.back().Get();
      if (auto found = FindEnclosingStmt(user, target, next_unsafe, text)) {
        return found;
      }
    }
    return EnclosingStmt{nullptr, s, next_unsafe};
  }
  if (s->m_Kind == Stmt::Kind::Block) {
    for (const auto& child : s->m_Statements) {
      if (auto found =
              FindEnclosingStmt(child.Get(), target, next_unsafe, text)) {
        if (found->stmt == child.Get()) {
          found->scope_end = s->m_Span.m_End;
        }
        return found;
      }
    }
    return std::nullopt;
  }
  if (s->m_Kind == Stmt::Kind::If || s->m_Kind == Stmt::Kind::IfLet || s->m_Kind == Stmt::Kind::While ||
      s->m_Kind == Stmt::Kind::For || s->m_Kind == Stmt::Kind::ConstFor) {
    for (const auto* branch : {s->m_Body.Get(), s->m_Otherwise.Get()}) {
      if (auto found = FindEnclosingStmt(branch, target, next_unsafe, text)) {
        return found;
      }
    }
    return EnclosingStmt{nullptr, s, next_unsafe};
  }
  if (s->m_Kind == Stmt::Kind::Match) {
    if (auto found =
            FindEnclosingStmtInExpr(s->m_Expr.Get(), target, next_unsafe, text)) {
      return found;
    }
    const bool synthetic_while_if_let =
        s->m_IfLetPattern && s->m_Span.m_Start + 3 <= text.size() &&
        text.compare(s->m_Span.m_Start, 3, "let") == 0;
    if (synthetic_while_if_let) {
      return std::nullopt;
    }
    return EnclosingStmt{nullptr, s, next_unsafe};
  }
  for (const auto* e : {s->m_Expr.Get(), s->m_Condition.Get(), s->m_Place.Get()}) {
    if (auto found = FindEnclosingStmtInExpr(e, target, next_unsafe, text)) {
      return found;
    }
  }
  const bool tail_expr = s->m_Kind == Stmt::Kind::Expression &&
                         (s->m_Span.m_End == 0 || s->m_Span.m_End > text.size() ||
                          text[s->m_Span.m_End - 1] != ';');
  if (tail_expr) {
    return std::nullopt;
  }
  return EnclosingStmt{nullptr, s, next_unsafe};
}
}  // namespace

std::optional<EnclosingStmt> FindStmtInModule(const Module& module, Span target,
                                              const std::string& text) {
  for (const auto& function : module.m_Functions) {
    if (auto found =
            FindEnclosingStmt(function.m_Body.Get(), target, false, text)) {
      found->function = &function;
      return found;
    }
  }
  return std::nullopt;
}

std::string AssocConstZero(const Type& t) {
  if (t.m_Form == Type::Form::Named) {
    if (t.m_Name == "bool") {
      return "false";
    }
    if (t.Character()) {
      return "'a'";
    }
    if (t.Integer()) {
      return "0";
    }
    if (t.Floating()) {
      return "0.0";
    }
    if (t.StringView()) {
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
  while (scalar->m_Form == Type::Form::Optional) {
    ++depth;
    scalar = scalar->m_Element.get();
  }
  if (!depth || scalar->m_Form != Type::Form::Named || scalar->m_Args ||
      !scalar->Bits()) {
    return std::nullopt;
  }
  std::string spelling(depth - 1, '(');
  spelling += scalar->m_Name.Str() + "?";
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
  while (element->m_Form == Type::Form::Optional) {
    ++depth;
    element = element->m_Element.get();
  }
  const auto& base = *element;
  if (base.m_Form != Type::Form::Named || base.m_Args) {
    return std::nullopt;
  }
  if (const auto literal = AssocConstZero(base); !literal.empty()) {
    if (depth) {
      return OptionalConstant(base, depth);
    }
    return DisplayType(type) + " = " + literal;
  }
  const Unit* unit = &home;
  auto name = base.m_Name.Str();
  if (const auto dot = name.rfind('.'); dot != std::string::npos) {
    unit = exact_unit(program, home, name.substr(0, dot));
    if (!unit) {
      return std::nullopt;
    }
    name.erase(0, dot + 1);
  }
  std::string spelling = &home == &root ? DisplayName(base.m_Name.Str()) : "";
  if (const auto symbol = unit->m_ImportedSymbols.find(name);
      symbol != unit->m_ImportedSymbols.end()) {
    const auto& binding = symbol->second;
    if (binding.m_Kind != Unit::ImportedSymbol::Kind::Alias ||
        binding.m_Unit >= program.m_Units.size() ||
        (unit != &home && !binding.m_Reexported)) {
      return std::nullopt;
    }
    if (binding.m_Reexported && spelling.empty()) {
      spelling = CallerName(program, root, *unit, name);
    }
    unit = program.m_Units[binding.m_Unit].get();
    name = binding.m_Name;
  }
  const auto& aliases = unit->m_Module.m_Aliases;
  const auto alias = std::ranges::find(aliases, name, &TypeAlias::m_Name);
  if (alias == aliases.end() || !alias->m_Resolved || alias->m_Poisoned ||
      !alias->m_Generics.empty() || (unit != &root && !alias->m_PublicSymbol)) {
    return std::nullopt;
  }
  if (spelling.empty()) {
    spelling = CallerName(program, root, *unit, name);
  }
  if (spelling.empty()) {
    return std::nullopt;
  }
  if (depth || alias->m_Resolved->m_Form == Type::Form::Optional) {
    return OptionalConstant(*alias->m_Resolved, depth);
  }
  const auto literal = AssocConstZero(*alias->m_Resolved);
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
  if (stmt.m_Kind != Stmt::Kind::Binding) {
    return false;
  }
  if (found.scope_end <= stmt.m_Span.m_End || tokens.empty()) {
    return true;
  }
  const auto& name = stmt.m_Name.Str();
  auto it = std::partition_point(
      tokens.begin(), tokens.end(),
      [&](const Token& t) { return t.m_Span.m_Start < stmt.m_Span.m_End; });
  for (; it != tokens.end() && it->m_Span.m_Start < found.scope_end; ++it) {
    if ((it->m_Kind == Token::Kind::Word && it->m_Text == name) ||
        (it->m_Kind == Token::Kind::Text && it->m_Text.find('{') != std::string::npos &&
         it->m_Text.find(name) != std::string::npos)) {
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
