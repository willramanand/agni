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

#include "DiagnosticRules.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "lsp/NavigationConformance.hpp"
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

namespace Agni::Lsp
{

// Match the workspace's LSP SymbolKind to the lookup the checker attempted.
// A bare binding can be a function value as well as a constant.
auto ImportCandidate(const DiagnosticFacts& facts, int kind) -> bool
{
    if (facts.m_Rule == DiagnosticRules::k_UnknownType.m_Name)
    {
        return kind == 23 || kind == 10 || kind == 26; // struct, enum or type alias
    }
    if (facts.m_Rule == DiagnosticRules::k_UnknownFunction.m_Name)
    {
        return kind == 12;
    }
    if (facts.m_Rule == DiagnosticRules::k_UnknownConstant.m_Name)
    {
        return kind == 14;
    }
    return facts.m_Rule == DiagnosticRules::k_UnknownBinding.m_Name && (kind == 12 || kind == 14);
}

auto ActionIdentifierChar(char c) -> bool
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

auto PlainIdentifier(const std::string& name) -> bool
{
    return !name.empty() && (name[0] < '0' || name[0] > '9') &&
           std::all_of(name.begin(), name.end(), ActionIdentifierChar);
}

// Bind a requirement's declaration in the caller. A matching short name in
// another module does not make it the same type. Prefer an imported module so
// that a generic parameter on the implementing type cannot shadow the name.
auto CallerName(const Program& program, const Unit& root, const Unit& home, const std::string& name) -> std::string
{
    if (&home == &root)
    {
        return name;
    }
    for (const auto& [k_Alias, k_Index] : root.m_Imports)
    {
        if (k_Index < program.m_Units.size() && program.m_Units[k_Index].get() == &home)
        {
            auto qualified = k_Alias;
            qualified.append("::").append(name);
            return qualified;
        }
    }
    for (const auto& [k_Alias, k_Symbol] : root.m_ImportedSymbols)
    {
        if (k_Symbol.m_Unit < program.m_Units.size() && program.m_Units[k_Symbol.m_Unit].get() == &home &&
            k_Symbol.m_Name == name)
        {
            return k_Alias;
        }
    }
    return {};
}

auto RequirementName(const Program& program, const Unit& root, const Unit& home, const std::string& name) -> std::string
{
    if (const auto k_Found = home.m_ImportedSymbols.find(name); k_Found != home.m_ImportedSymbols.end())
    {
        const auto& symbol = k_Found->second;
        if (symbol.m_Unit >= program.m_Units.size())
        {
            return {};
        }
        return CallerName(program, root, *program.m_Units[symbol.m_Unit], symbol.m_Name);
    }
    const auto k_Visibility = [&](const auto& items) -> std::optional<bool>
    {
        for (const auto& item : items)
        {
            if (item.m_Name == name)
            {
                return item.m_PublicSymbol;
            }
        }
        return std::nullopt;
    };
    const auto& module = home.m_Module;
    auto visible = k_Visibility(module.m_Structures);
    if (!visible)
    {
        visible = k_Visibility(module.m_Enumerations);
    }
    if (!visible)
    {
        visible = k_Visibility(module.m_Aliases);
    }
    if (!visible)
    {
        visible = k_Visibility(module.m_Interfaces);
    }
    if (!visible)
    {
        visible = k_Visibility(module.m_Constants);
    }
    if (!visible)
    {
        return name; // language type or keyword
    }
    return *visible ? CallerName(program, root, home, name) : std::string{};
}

// Read each original token once. Spelling a foreign type as d::T or replacing
// a type parameter with the caller's V must never feed another substitution.
auto RequirementSignature(const Program& program, const Unit& root, const Unit& home, const Interface& interface,
                          const ConformanceDecl& conformance, const Function& requirement, const std::string& owner)
    -> std::optional<std::string>
{
    const auto& text = root.m_Source->m_Text;
    const auto& source = *home.m_Source;
    const auto k_Span = requirement.m_Span;
    if (k_Span.m_Start >= k_Span.m_End || k_Span.m_End > source.m_Text.size() || source.m_Text[k_Span.m_End - 1] != ';')
    {
        return std::nullopt;
    }
    Source signature{source.m_Path, source.m_Text.substr(k_Span.m_Start, k_Span.m_End - k_Span.m_Start - 1), {}};
    std::vector<Token> tokens;
    if (!TryLex(signature, tokens))
    {
        return std::nullopt;
    }
    size_t k_Fn = 0;
    while (k_Fn < tokens.size() &&
           (tokens[k_Fn].m_Text == "unsafe" || tokens[k_Fn].m_Text == "mut" || tokens[k_Fn].m_Text == "move"))
    {
        ++k_Fn;
    }
    if (k_Fn >= tokens.size() || tokens[k_Fn].m_Text != "fn")
    {
        return std::nullopt;
    }
    const size_t k_Method = k_Fn + 1;
    size_t k_Open = k_Method + 1;
    if (k_Method + 3 < tokens.size() && tokens[k_Method].m_Text == "Self" && tokens[k_Method + 1].m_Text == "::" &&
        tokens[k_Method + 2].m_Text == requirement.m_Name && tokens[k_Method + 3].m_Text == "(")
    {
        k_Open = k_Method + 3;
    }
    else if (tokens.size() <= k_Method + 1 || tokens[k_Method].m_Text != requirement.m_Name ||
             tokens[k_Method + 1].m_Text != "(")
    {
        return std::nullopt;
    }
    const bool k_Beta = root.m_Module.m_LanguageMode == LanguageMode::Beta2026;
    const std::string_view k_Sep = (k_Beta && requirement.m_AssociatedSyntax) ? "::" : ".";
    std::string result =
        signature.m_Text.substr(0, tokens[k_Method].m_Span.m_Start) + owner + std::string(k_Sep) + requirement.m_Name;
    size_t copied = tokens[k_Open].m_Span.m_Start;
    const auto& arguments = conformance.m_InterfaceType.m_Args;
    const auto* generics = &conformance.m_StatementGenerics;
    if (conformance.m_Owner)
    {
        const auto k_Index = *conformance.m_Owner;
        generics = conformance.m_OwnerEnumeration ? &root.m_Module.m_Enumerations[k_Index].m_Generics
                                                  : &root.m_Module.m_Structures[k_Index].m_Generics;
    }
    // A generic owner's bare name cannot stand in for its instantiation.
    const std::string k_Self = generics->empty() ? owner : "Self";
    const auto k_Shadowed = [&](const std::string& type)
    {
        // A method cannot introduce an owner parameter named like the
        // module alias in a qualified path, even when the item name differs.
        const auto k_Head = type.substr(0, type.find("::"));
        return std::ranges::find(*generics, k_Head, &GenericParam::m_Name) != generics->end();
    };
    size_t parameter = HasSynthesizedSelfParam(requirement) ? 1 : 0;
    int parenDepth = 0;
    for (size_t i = k_Open; i + 1 < tokens.size(); ++i)
    {
        const auto& token = tokens[i];
        if (token.m_Text == "(")
        {
            ++parenDepth;
            continue;
        }
        if (token.m_Text == ")")
        {
            if (parenDepth > 0)
            {
                --parenDepth;
            }
            continue;
        }
        if (token.m_Kind != Token::Kind::Word)
        {
            continue;
        }
        if (parenDepth == 1 && tokens[i + 1].m_Text == ":")
        {
            if (parameter < requirement.m_Parameters.size() &&
                requirement.m_Parameters[parameter].m_Span.m_Start == k_Span.m_Start + token.m_Span.m_Start)
            {
                ++parameter;
            }
            continue;
        }
        if (parameter < requirement.m_Parameters.size() &&
            requirement.m_Parameters[parameter].m_Span.m_Start == k_Span.m_Start + token.m_Span.m_Start)
        {
            ++parameter;
            continue;
        }
        const auto& word = token.m_Text;
        if (word == "from" && !requirement.m_BorrowFrom.empty() && tokens[i + 1].m_Text == requirement.m_BorrowFrom)
        {
            break; // the remaining tokens are binding and field names
        }
        if (tokens[i - 1].m_Text == "." || tokens[i - 1].m_Text == "::")
        {
            continue; // the associated name in Self.T / Self::T is not a parameter
        }
        std::string replacement;
        if (word == "Self")
        {
            if (tokens[i + 1].m_Text == "." || tokens[i + 1].m_Text == "::")
            {
                continue;
            }
            replacement = k_Self;
        }
        else if (const auto k_Generic = std::ranges::find(interface.m_Generics, word, &GenericParam::m_Name);
                 k_Generic != interface.m_Generics.end())
        {
            const auto k_Index = static_cast<size_t>(k_Generic - interface.m_Generics.begin());
            if (arguments && k_Index < arguments->size())
            {
                const auto k_Arg = (*arguments)[k_Index].m_Span;
                const auto k_List = conformance.m_InterfaceSpan;
                if (k_List.m_Start >= k_List.m_End || k_List.m_End > text.size() || k_Arg.m_Start <= k_List.m_Start ||
                    k_Arg.m_End > k_List.m_End || k_Arg.m_Start >= k_Arg.m_End)
                {
                    return std::nullopt;
                }
                // A final `>>` can be one token. The parser consumes its first
                // angle for the argument while leaving the token for the list.
                const auto k_End =
                    k_Index + 1 == arguments->size() && text[k_List.m_End - 2] == '>' ? k_List.m_End - 1 : k_Arg.m_End;
                replacement = text.substr(k_Arg.m_Start, k_End - k_Arg.m_Start);
            }
            else if (k_Generic->m_DefaultType && k_Generic->m_DefaultType->m_Name == "Self")
            {
                replacement = k_Self;
            }
        }
        else if (tokens[i + 1].m_Text == "::")
        {
            std::string prefix = word;
            while (i + 2 < tokens.size() && tokens[i + 1].m_Text == "::")
            {
                i += 2;
                if (i + 1 < tokens.size() && tokens[i + 1].m_Text == "::")
                {
                    prefix += "." + tokens[i].m_Text;
                }
            }
            if (&home == &root)
            {
                continue;
            }
            const auto* unit = ExactUnit(program, home, prefix);
            if (!unit)
            {
                return std::nullopt;
            }
            replacement = CallerName(program, root, *unit, tokens[i].m_Text);
            if (k_Shadowed(replacement))
            {
                return std::nullopt;
            }
        }
        else if (&home != &root)
        {
            replacement = RequirementName(program, root, home, word);
            if (k_Shadowed(replacement))
            {
                return std::nullopt;
            }
        }
        else
        {
            if (k_Shadowed(word))
            {
                return std::nullopt;
            }
            continue;
        }
        if (replacement.empty())
        {
            return std::nullopt;
        }
        result.append(signature.m_Text, copied, token.m_Span.m_Start - copied);
        result += replacement;
        copied = tokens[i].m_Span.m_End;
    }
    result.append(signature.m_Text, copied);
    return result;
}

auto MatchAt(const Stmt* s, Span span) -> const Expr*
{
    if (!s)
    {
        return nullptr;
    }
    for (const auto* e : {s->m_Expr.Get(), s->m_Condition.Get(), s->m_Place.Get()})
    {
        if (const auto* found = MatchAt(e, span))
        {
            return found;
        }
    }
    for (const auto& child : s->m_Statements)
    {
        if (const auto* found = MatchAt(child.Get(), span))
        {
            return found;
        }
    }
    for (const auto* child : {s->m_Body.Get(), s->m_Otherwise.Get(), s->m_Init.Get(), s->m_Increment.Get()})
    {
        if (const auto* found = MatchAt(child, span))
        {
            return found;
        }
    }
    return nullptr;
}

// The match expression the diagnostic span names, searched through the function
// bodies.
auto MatchAt(const Expr* e, Span span) -> const Expr*
{
    if (!e)
    {
        return nullptr;
    }
    if (e->m_Kind == Expr::Kind::Match && e->m_Span.m_Start == span.m_Start && e->m_Span.m_End == span.m_End)
    {
        return e;
    }
    for (const auto& arg : e->m_Args)
    {
        if (const auto* found = MatchAt(arg.Get(), span))
        {
            return found;
        }
    }
    for (const auto& arm : e->m_Arms)
    {
        if (const auto* found = MatchAt(arm->m_Guard.Get(), span))
        {
            return found;
        }
        if (const auto* found = MatchAt(arm->m_Expr.Get(), span))
        {
            return found;
        }
        if (const auto* found = MatchAt(arm->m_Body.Get(), span))
        {
            return found;
        }
    }
    return nullptr;
}

auto LineIndent(const std::string& text, size_t at) -> std::string
{
    auto start = at;
    while (start > 0 && text[start - 1] != '\n')
    {
        --start;
    }
    auto end = start;
    while (end < text.size() && (text[end] == ' ' || text[end] == '\t'))
    {
        ++end;
    }
    return text.substr(start, end - start);
}

auto Trimmed(std::string_view text) -> std::string
{
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front())))
    {
        text.remove_prefix(1);
    }
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())))
    {
        text.remove_suffix(1);
    }
    return std::string(text);
}

// True when `keyword` ends at `before` (after skipping whitespace) as a whole
// word.
auto KeywordBefore(const std::string& text, size_t at, std::string_view keyword) -> bool
{
    while (at > 0 && std::isspace(static_cast<unsigned char>(text[at - 1])))
    {
        --at;
    }
    const auto k_N = keyword.size();
    return at >= k_N && text.compare(at - k_N, k_N, keyword) == 0 &&
           (at == k_N || !ActionIdentifierChar(text[at - k_N - 1]));
}

namespace
{
auto FindEnclosingStmt(const Stmt* s, Span target, bool inUnsafe, const std::string& text)
    -> std::optional<EnclosingStmt>;

auto FindEnclosingStmtInExpr(const Expr* e, Span target, bool inUnsafe, const std::string& text)
    -> std::optional<EnclosingStmt>
{
    if (!e)
    {
        return std::nullopt;
    }
    for (const auto& arg : e->m_Args)
    {
        if (auto found = FindEnclosingStmtInExpr(arg.Get(), target, inUnsafe, text))
        {
            return found;
        }
    }
    for (const auto& arm : e->m_Arms)
    {
        if (auto found = FindEnclosingStmtInExpr(arm->m_Guard.Get(), target, inUnsafe, text))
        {
            return found;
        }
        if (auto found = FindEnclosingStmtInExpr(arm->m_Expr.Get(), target, inUnsafe, text))
        {
            return found;
        }
        if (auto found = FindEnclosingStmt(arm->m_Body.Get(), target, inUnsafe, text))
        {
            return found;
        }
    }
    return std::nullopt;
}

// Innermost wrappable statement enclosing `target`, skipping synthetic parser
// wrappers.
auto FindEnclosingStmt(const Stmt* s, Span target, bool inUnsafe, const std::string& text)
    -> std::optional<EnclosingStmt>
{
    if (!s || target.m_Start < s->m_Span.m_Start || target.m_End > s->m_Span.m_End || s->m_DestructurePart ||
        s->m_DestructureEnd || (s->m_Kind == Stmt::Kind::Binding && s->m_Name.StartsWith('$')))
    {
        return std::nullopt;
    }
    const bool k_NextUnsafe = inUnsafe || s->m_UnsafeBlock;
    if (s->m_RangeFor || s->m_ForIn)
    {
        if (!s->m_Statements.empty() && s->m_Statements.back() && s->m_Statements.back()->m_Body &&
            !s->m_Statements.back()->m_Body->m_Statements.empty())
        {
            const auto* user = s->m_Statements.back()->m_Body->m_Statements.back().Get();
            if (auto found = FindEnclosingStmt(user, target, k_NextUnsafe, text))
            {
                return found;
            }
        }
        return EnclosingStmt{nullptr, s, k_NextUnsafe};
    }
    if (s->m_Kind == Stmt::Kind::Block)
    {
        for (const auto& child : s->m_Statements)
        {
            if (auto found = FindEnclosingStmt(child.Get(), target, k_NextUnsafe, text))
            {
                if (found->m_Stmt == child.Get())
                {
                    found->m_ScopeEnd = s->m_Span.m_End;
                }
                return found;
            }
        }
        return std::nullopt;
    }
    if (s->m_Kind == Stmt::Kind::If || s->m_Kind == Stmt::Kind::IfLet || s->m_Kind == Stmt::Kind::While ||
        s->m_Kind == Stmt::Kind::For || s->m_Kind == Stmt::Kind::ConstFor)
    {
        for (const auto* branch : {s->m_Body.Get(), s->m_Otherwise.Get()})
        {
            if (auto found = FindEnclosingStmt(branch, target, k_NextUnsafe, text))
            {
                return found;
            }
        }
        return EnclosingStmt{nullptr, s, k_NextUnsafe};
    }
    if (s->m_Kind == Stmt::Kind::Match)
    {
        if (auto found = FindEnclosingStmtInExpr(s->m_Expr.Get(), target, k_NextUnsafe, text))
        {
            return found;
        }
        const bool k_SyntheticWhileIfLet =
            s->m_IfLetPattern && s->m_Span.m_Start + 3 <= text.size() && text.compare(s->m_Span.m_Start, 3, "let") == 0;
        if (k_SyntheticWhileIfLet)
        {
            return std::nullopt;
        }
        return EnclosingStmt{nullptr, s, k_NextUnsafe};
    }
    for (const auto* e : {s->m_Expr.Get(), s->m_Condition.Get(), s->m_Place.Get()})
    {
        if (auto found = FindEnclosingStmtInExpr(e, target, k_NextUnsafe, text))
        {
            return found;
        }
    }
    const bool k_TailExpr = s->m_Kind == Stmt::Kind::Expression &&
                            (s->m_Span.m_End == 0 || s->m_Span.m_End > text.size() || text[s->m_Span.m_End - 1] != ';');
    if (k_TailExpr)
    {
        return std::nullopt;
    }
    return EnclosingStmt{nullptr, s, k_NextUnsafe};
}
} // namespace

auto FindStmtInModule(const Module& module, Span target, const std::string& text) -> std::optional<EnclosingStmt>
{
    for (const auto& function : module.m_Functions)
    {
        if (auto found = FindEnclosingStmt(function.m_Body.Get(), target, false, text))
        {
            found->m_Function = &function;
            return found;
        }
    }
    return std::nullopt;
}

auto AssocConstZero(const Type& t) -> std::string
{
    if (t.m_Form == Type::Form::Named)
    {
        if (t.m_Name == "bool")
        {
            return "false";
        }
        if (t.Character())
        {
            return "'a'";
        }
        if (t.Integer())
        {
            return "0";
        }
        if (t.Floating())
        {
            return "0.0";
        }
        if (t.StringView())
        {
            return "\"\"";
        }
    }
    return {};
}

// A null constant needs an explicitly optional declaration. The early
// constant pass also needs its element in canonical form. Peel both the
// written and aliased optionals, but never expose a nominal or borrowed type.
auto OptionalConstant(const Type& type, size_t depth) -> std::optional<std::string>
{
    const Type* scalar = &type;
    while (scalar->m_Form == Type::Form::Optional)
    {
        ++depth;
        scalar = scalar->m_Element.get();
    }
    if (!depth || scalar->m_Form != Type::Form::Named || scalar->m_Args || !scalar->Bits())
    {
        return std::nullopt;
    }
    std::string spelling(depth - 1, '(');
    spelling += scalar->m_Name.Str() + "?";
    for (size_t i = 1; i < depth; ++i)
    {
        spelling += ")?";
    }
    return spelling + " = null";
}

// Read a previously checked alias without resolving new types or spending
// the caller's type expansion budget. Check visibility even for optionals.
auto AssocConstStub(const Program& program, const Unit& root, const Unit& home, const Type& type)
    -> std::optional<std::string>
{
    const Type* element = &type;
    size_t depth = 0;
    while (element->m_Form == Type::Form::Optional)
    {
        ++depth;
        element = element->m_Element.get();
    }
    const auto& base = *element;
    if (base.m_Form != Type::Form::Named || base.m_Args)
    {
        return std::nullopt;
    }
    if (const auto k_Literal = AssocConstZero(base); !k_Literal.empty())
    {
        if (depth)
        {
            return OptionalConstant(base, depth);
        }
        return DisplayType(type) + " = " + k_Literal;
    }
    const Unit* unit = &home;
    auto name = base.m_Name.Str();
    if (const auto k_Dot = name.rfind('.'); k_Dot != std::string::npos)
    {
        unit = ExactUnit(program, home, name.substr(0, k_Dot));
        if (!unit)
        {
            return std::nullopt;
        }
        name.erase(0, k_Dot + 1);
    }
    std::string spelling = &home == &root ? DisplayName(base.m_Name.Str()) : "";
    if (const auto k_Symbol = unit->m_ImportedSymbols.find(name); k_Symbol != unit->m_ImportedSymbols.end())
    {
        const auto& binding = k_Symbol->second;
        if (binding.m_Kind != Unit::ImportedSymbol::Kind::Alias || binding.m_Unit >= program.m_Units.size() ||
            (unit != &home && !binding.m_Reexported))
        {
            return std::nullopt;
        }
        if (binding.m_Reexported && spelling.empty())
        {
            spelling = CallerName(program, root, *unit, name);
        }
        unit = program.m_Units[binding.m_Unit].get();
        name = binding.m_Name;
    }
    const auto& aliases = unit->m_Module.m_Aliases;
    const auto k_Alias = std::ranges::find(aliases, name, &TypeAlias::m_Name);
    if (k_Alias == aliases.end() || !k_Alias->m_Resolved || k_Alias->m_Poisoned || !k_Alias->m_Generics.empty() ||
        (unit != &root && !k_Alias->m_PublicSymbol))
    {
        return std::nullopt;
    }
    if (spelling.empty())
    {
        spelling = CallerName(program, root, *unit, name);
    }
    if (spelling.empty())
    {
        return std::nullopt;
    }
    if (depth || k_Alias->m_Resolved->m_Form == Type::Form::Optional)
    {
        return OptionalConstant(*k_Alias->m_Resolved, depth);
    }
    const auto k_Literal = AssocConstZero(*k_Alias->m_Resolved);
    if (k_Literal.empty())
    {
        return std::nullopt;
    }
    return spelling + " = " + k_Literal;
}

// A failure in the initializer can stop checking before later references
// resolve. Do not move a declaration into a block that hides it from a use.
auto UnsafeWrapHidesBinding(const EnclosingStmt& found, const std::vector<Token>& tokens) -> bool
{
    const auto& stmt = *found.m_Stmt;
    if (stmt.m_Kind != Stmt::Kind::Binding)
    {
        return false;
    }
    if (found.m_ScopeEnd <= stmt.m_Span.m_End || tokens.empty())
    {
        return true;
    }
    const auto& name = stmt.m_Name.Str();
    auto it = std::partition_point(tokens.begin(), tokens.end(),
                                   [&](const Token& t)
                                   {
                                       return t.m_Span.m_Start < stmt.m_Span.m_End;
                                   });
    for (; it != tokens.end() && it->m_Span.m_Start < found.m_ScopeEnd; ++it)
    {
        if ((it->m_Kind == Token::Kind::Word && it->m_Text == name) ||
            (it->m_Kind == Token::Kind::Text && it->m_Text.find('{') != std::string::npos &&
             it->m_Text.find(name) != std::string::npos))
        {
            return true;
        }
    }
    return false;
}

auto UnsafeWrapEdits(const std::string& text, Span stmtSpan) -> std::vector<std::pair<Span, std::string>>
{
    const std::string_view k_Stmt(text.data() + stmtSpan.m_Start, stmtSpan.m_End - stmtSpan.m_Start);
    if (k_Stmt.find('\n') == std::string_view::npos)
    {
        return {{Span{stmtSpan.m_Start, stmtSpan.m_Start}, "unsafe { "}, {Span{stmtSpan.m_End, stmtSpan.m_End}, " }"}};
    }
    const auto k_Indent = LineIndent(text, stmtSpan.m_Start);
    const std::string k_Newline = k_Stmt.find("\r\n") == std::string_view::npos ? "\n" : "\r\n";
    std::vector<std::pair<Span, std::string>> edits;
    edits.emplace_back(Span{stmtSpan.m_Start, stmtSpan.m_Start}, "unsafe {" + k_Newline + k_Indent + "    ");
    for (size_t i = stmtSpan.m_Start; i < stmtSpan.m_End; ++i)
    {
        if (text[i] == '\n')
        {
            const size_t k_Next = i + 1;
            if (k_Next < stmtSpan.m_End && text[k_Next] != '\n' && text[k_Next] != '\r')
            {
                edits.emplace_back(Span{k_Next, k_Next}, "    ");
            }
        }
    }
    edits.emplace_back(Span{stmtSpan.m_End, stmtSpan.m_End}, k_Newline + k_Indent + "}");
    return edits;
}

} // namespace Agni::Lsp
