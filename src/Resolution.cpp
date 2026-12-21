// Editor resolution support: precise identifier spans and declaration rendering.
// The checker records use sites through these helpers; diagnostics can also render generated types.
#include "analysis/Resolution.hpp"

#include "analysis/ResolutionIndex.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "ImportInsertion.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "model/WideConstant.hpp"
#include "source/PackageSpelling.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "syntax/PathSpans.hpp"

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Agni
{
namespace
{
auto DisplayField(const Field& field) -> std::string
{
    return std::string(field.m_PublicSymbol ? "pub " : "") + field.m_Name + ": " + DisplayType(field.m_Type);
}
auto FormatWide(Wide n) -> std::string
{
    if (n == 0)
    {
        return "0";
    }
    const bool k_Negative = n < 0;
    if (k_Negative)
    {
        n = -n;
    }
    std::string out;
    while (n > 0)
    {
        out += static_cast<char>('0' + static_cast<int>(n % 10));
        n /= 10;
    }
    if (k_Negative)
    {
        out += '-';
    }
    std::reverse(out.begin(), out.end());
    return out;
}
auto DisplayVariant(const Enumeration& enumeration, const Variant& variant) -> std::string
{
    std::string result = enumeration.m_Name + '.' + variant.m_Name;
    if (!variant.m_Fields.empty())
    {
        result += " { ";
        for (size_t i = 0; i < variant.m_Fields.size(); ++i)
        {
            result += (i ? ", " : "") + DisplayField(variant.m_Fields[i]);
        }
        result += " }";
    }
    else if (enumeration.HasBackingInt() && variant.m_HasDiscriminant)
    {
        result += " = " + FormatWide(variant.m_DiscriminantValue);
    }
    return result;
}
auto ModuleLine(const Module& module) -> std::string
{
    return "module " + DisplayName(module.m_Name) + '\n';
}
auto EscapeDisplayText(std::string_view text) -> std::string
{
    std::string out;
    out.reserve(text.size());
    for (const char k_Ch : text)
    {
        switch (k_Ch)
        {
        case '\\':
            out += "\\\\";
            break;
        case '"':
            out += "\\\"";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        case '\0':
            out += "\\0";
            break;
        default:
            out += k_Ch;
            break;
        }
    }
    return out;
}
auto FormatDisplayChar(std::string_view scalarDecimal, bool byteLiteral) -> std::string
{
    unsigned long code = 0;
    bool valid = !scalarDecimal.empty();
    for (const char k_Ch : scalarDecimal)
    {
        if (k_Ch < '0' || k_Ch > '9' || code > 0x10fffful)
        {
            valid = false;
            break;
        }
        code = code * 10ul + static_cast<unsigned long>(k_Ch - '0');
    }
    std::string out = byteLiteral ? "b'" : "'";
    if (valid && code == '\'')
    {
        out += "\\'";
    }
    else if (valid && code == '\\')
    {
        out += "\\\\";
    }
    else if (valid && code == '\n')
    {
        out += "\\n";
    }
    else if (valid && code == '\r')
    {
        out += "\\r";
    }
    else if (valid && code == '\t')
    {
        out += "\\t";
    }
    else if (valid && code == 0)
    {
        out += "\\0";
    }
    else if (valid && code >= 0x20ul && code <= 0x7eul)
    {
        out += static_cast<char>(code);
    }
    else
    {
        return std::string(scalarDecimal);
    }
    out += '\'';
    return out;
}
auto ReplaceDotsWithColons(const std::string& text) -> std::string
{
    std::string out;
    out.reserve(text.size() + 2);
    for (const char k_Ch : text)
    {
        if (k_Ch == '.')
        {
            out += "::";
        }
        else
        {
            out += k_Ch;
        }
    }
    return out;
}
auto RenderDefaultExpr(const Expr& expr) -> std::string
{
    std::string body;
    switch (expr.m_Kind)
    {
    case Expr::Kind::Integer:
        switch (expr.m_Literal)
        {
        case Expr::Literal::Number:
            body = !expr.m_Text.empty() ? expr.m_Text : (expr.m_Constant ? FormatWide(*expr.m_Constant) : std::string{});
            break;
        case Expr::Literal::Char:
            body = FormatDisplayChar(expr.m_Text, false);
            break;
        case Expr::Literal::Byte:
            body = FormatDisplayChar(expr.m_Text, true);
            break;
        case Expr::Literal::Text:
            body = '"' + EscapeDisplayText(expr.m_Text) + '"';
            break;
        case Expr::Literal::CText:
            body = "c\"" + EscapeDisplayText(expr.m_Text) + '"';
            break;
        case Expr::Literal::WText:
            body = "w\"" + EscapeDisplayText(expr.m_Text) + '"';
            break;
        case Expr::Literal::Bytes:
        case Expr::Literal::DirEntries:
            body = expr.m_Text;
            break;
        }
        break;
    case Expr::Kind::Float:
    case Expr::Kind::Boolean:
        body = expr.m_Text;
        break;
    case Expr::Kind::Null:
        body = "null";
        break;
    case Expr::Kind::Name:
        body = expr.m_TypeLevelPath ? ReplaceDotsWithColons(expr.m_Text) : expr.m_Text;
        break;
    case Expr::Kind::Variant:
        body = '.' + expr.m_Text;
        if (!expr.m_Args.empty())
        {
            body += '(';
            for (size_t i = 0; i < expr.m_Args.size(); ++i)
            {
                if (i > 0)
                {
                    body += ", ";
                }
                if (expr.m_Args[i])
                {
                    body += RenderDefaultExpr(*expr.m_Args[i]);
                }
            }
            body += ')';
        }
        break;
    case Expr::Kind::Unary:
        body = expr.m_Text + (expr.m_Args.empty() || !expr.m_Args[0] ? std::string{} : RenderDefaultExpr(*expr.m_Args[0]));
        break;
    case Expr::Kind::Binary:
        if (expr.m_Args.size() >= 2 && expr.m_Args[0] && expr.m_Args[1])
        {
            body = RenderDefaultExpr(*expr.m_Args[0]) + ' ' + expr.m_Text + ' ' + RenderDefaultExpr(*expr.m_Args[1]);
        }
        else
        {
            body = expr.m_Text;
        }
        break;
    case Expr::Kind::Cast:
        if (!expr.m_Args.empty() && expr.m_Args[0])
        {
            body = RenderDefaultExpr(*expr.m_Args[0]) + " as " + DisplayType(expr.m_CastType.Get());
        }
        break;
    case Expr::Kind::Initializer:
        if (!expr.m_Text.empty())
        {
            body = expr.m_Text + " { ";
            for (size_t i = 0; i < expr.m_Args.size(); ++i)
            {
                if (i > 0)
                {
                    body += ", ";
                }
                if (i < expr.m_FieldNames.size() && !expr.m_FieldNames[i].empty())
                {
                    body += expr.m_FieldNames[i] + ": ";
                }
                if (expr.m_Args[i])
                {
                    body += RenderDefaultExpr(*expr.m_Args[i]);
                }
            }
            body += expr.m_Args.empty() ? "}" : " }";
        }
        else if (!expr.m_FieldNames.empty() && expr.m_FieldNames[0] == "0")
        {
            body = '(';
            for (size_t i = 0; i < expr.m_Args.size(); ++i)
            {
                if (i > 0)
                {
                    body += ", ";
                }
                if (expr.m_Args[i])
                {
                    body += RenderDefaultExpr(*expr.m_Args[i]);
                }
            }
            body += ')';
        }
        else
        {
            body = expr.m_Args.empty() ? "{}" : "{ ";
            for (size_t i = 0; i < expr.m_Args.size(); ++i)
            {
                if (i > 0)
                {
                    body += ", ";
                }
                if (i < expr.m_FieldNames.size() && !expr.m_FieldNames[i].empty())
                {
                    body += expr.m_FieldNames[i] + ": ";
                }
                if (expr.m_Args[i])
                {
                    body += RenderDefaultExpr(*expr.m_Args[i]);
                }
            }
            if (!expr.m_Args.empty())
            {
                body += " }";
            }
        }
        break;
    case Expr::Kind::Member:
        if (!expr.m_Args.empty() && expr.m_Args[0])
        {
            body = RenderDefaultExpr(*expr.m_Args[0]) + '.' + expr.m_Text;
        }
        break;
    case Expr::Kind::ArrayLiteral:
        body = '[';
        for (size_t i = 0; i < expr.m_Args.size(); ++i)
        {
            if (i > 0)
            {
                body += ", ";
            }
            if (expr.m_Args[i])
            {
                body += RenderDefaultExpr(*expr.m_Args[i]);
            }
        }
        body += ']';
        break;
    case Expr::Kind::ArrayRepeat:
        body = '[';
        if (!expr.m_Args.empty() && expr.m_Args[0])
        {
            body += RenderDefaultExpr(*expr.m_Args[0]);
        }
        body += "; ";
        if (expr.m_Count)
        {
            body += RenderDefaultExpr(*expr.m_Count);
        }
        body += ']';
        break;
    case Expr::Kind::Call:
        if (!expr.m_Args.empty() && expr.m_Args[0])
        {
            body = RenderDefaultExpr(*expr.m_Args[0]) + '(';
            for (size_t i = 1; i < expr.m_Args.size(); ++i)
            {
                if (i > 1)
                {
                    body += ", ";
                }
                if (expr.m_Args[i])
                {
                    body += RenderDefaultExpr(*expr.m_Args[i]);
                }
            }
            body += ')';
        }
        break;
    case Expr::Kind::Present:
        if (!expr.m_Args.empty() && expr.m_Args[0])
        {
            body = RenderDefaultExpr(*expr.m_Args[0]);
        }
        break;
    case Expr::Kind::OptionalTest:
    case Expr::Kind::Borrow:
    case Expr::Kind::Dereference:
    case Expr::Kind::Move:
    case Expr::Kind::MethodCall:
    case Expr::Kind::Temporary:
    case Expr::Kind::PlaceValue:
    case Expr::Kind::New:
    case Expr::Kind::Match:
    case Expr::Kind::Try:
    case Expr::Kind::Await:
    case Expr::Kind::Index:
    case Expr::Kind::Length:
    case Expr::Kind::Subslice:
    case Expr::Kind::RawAddress:
    case Expr::Kind::PointerMethod:
        body = expr.m_Text;
        break;
    }
    return expr.m_Parenthesized ? '(' + body + ')' : body;
}
} // namespace
auto DisplayFunction(const Function& function, std::string_view sourceText) -> std::string
{
    const bool k_Beta2026 = function.m_WrittenReceiverMode != Function::WrittenReceiverMode::None ||
                            function.m_AssociatedSyntax || HasParameterDefaults(function);
    std::string result = function.m_PublicSymbol ? "pub " : "";
    if (function.m_UnsafeFunction)
    {
        result += "unsafe ";
    }
    if (k_Beta2026)
    {
        switch (function.m_WrittenReceiverMode)
        {
        case Function::WrittenReceiverMode::Mutable:
            result += "mut fn ";
            break;
        case Function::WrittenReceiverMode::ByValue:
            result += "move fn ";
            break;
        case Function::WrittenReceiverMode::None:
        case Function::WrittenReceiverMode::Shared:
        case Function::WrittenReceiverMode::FieldView:
            result += "fn ";
            break;
        }
    }
    else
    {
        result += "fn ";
    }
    if (!function.m_DestructorTarget.empty())
    {
        result += "drop " + function.m_DestructorTarget;
    }
    else if (function.m_AssociatedSyntax)
    {
        result += ReplaceDotsWithColons(function.m_Name);
    }
    else
    {
        result += function.m_Name;
    }
    result += '(';
    const bool k_OmitImplicitSelf = function.m_WrittenReceiverMode == Function::WrittenReceiverMode::Shared ||
                                    function.m_WrittenReceiverMode == Function::WrittenReceiverMode::Mutable ||
                                    function.m_WrittenReceiverMode == Function::WrittenReceiverMode::ByValue;
    bool firstParam = true;
    for (size_t i = 0; i < function.m_Parameters.size(); ++i)
    {
        const auto& parameter = function.m_Parameters[i];
        if (k_OmitImplicitSelf && i == 0 && parameter.m_Name == "self")
        {
            continue;
        }
        result += (firstParam ? "" : ", ") + std::string(parameter.m_Params ? "params " : "") +
                  std::string(parameter.m_Pinning ? "pin " : "") +
                  std::string(parameter.m_MutableBinding ? "var " : "") + parameter.m_Name + ": " +
                  DisplayType(parameter.m_Type);
        firstParam = false;
        if (k_Beta2026 && function.m_WrittenReceiverMode == Function::WrittenReceiverMode::FieldView && i == 0 &&
            parameter.m_Name == "self" && !function.m_ReceiverViewEntries.empty())
        {
            result += ".{";
            for (size_t e = 0; e < function.m_ReceiverViewEntries.size(); ++e)
            {
                const auto& entry = function.m_ReceiverViewEntries[e];
                if (e > 0)
                {
                    result += ", ";
                }
                if (entry.starts_with("mut:"))
                {
                    result += entry.substr(4);
                }
                else if (entry.starts_with("&:"))
                {
                    result += '&' + entry.substr(2);
                }
                else
                {
                    result += entry;
                }
            }
            result += '}';
        }
        if (parameter.m_HasDefault)
        {
            std::string written;
            if (!sourceText.empty() && parameter.m_DefaultSpan.m_Start < parameter.m_DefaultSpan.m_End &&
                parameter.m_DefaultSpan.m_End <= sourceText.size())
            {
                auto isWs = [](char c) -> bool { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
                size_t at = parameter.m_DefaultSpan.m_Start;
                while (at < parameter.m_DefaultSpan.m_End && isWs(sourceText[at]))
                {
                    ++at;
                }
                if (at < parameter.m_DefaultSpan.m_End && sourceText[at] == '=')
                {
                    ++at;
                    while (at < parameter.m_DefaultSpan.m_End && isWs(sourceText[at]))
                    {
                        ++at;
                    }
                }
                bool space = false;
                char quote = '\0';
                bool escaped = false;
                for (; at < parameter.m_DefaultSpan.m_End; ++at)
                {
                    const char k_C = sourceText[at];
                    if (quote != '\0')
                    {
                        written += k_C;
                        if (escaped)
                        {
                            escaped = false;
                        }
                        else if (k_C == '\\')
                        {
                            escaped = true;
                        }
                        else if (k_C == quote)
                        {
                            quote = '\0';
                        }
                        continue;
                    }
                    if (isWs(k_C))
                    {
                        space = !written.empty();
                        continue;
                    }
                    if (space)
                    {
                        written += ' ';
                        space = false;
                    }
                    written += k_C;
                    if (k_C == '"' || k_C == '\'')
                    {
                        quote = k_C;
                        escaped = false;
                    }
                }
            }
            if (!written.empty())
            {
                result += " = " + written;
            }
            else if (parameter.m_DefaultExpr)
            {
                result += " = " + RenderDefaultExpr(*parameter.m_DefaultExpr);
            }
        }
    }
    result += ')';
    if (function.m_NeverResult)
    {
        result += ": never"; // H2.1d rewrites the result to void; show the spelling
    }
    else if (function.m_Result.m_Form == Type::Form::Result)
    {
        if (function.m_Result.m_Element->m_Name != "void")
        {
            result += ": " + DisplayType(*function.m_Result.m_Element);
        }
        result += " fails " + DisplayType(*function.m_Result.m_Error);
    }
    else if (function.m_Result.m_Name != "void")
    {
        result += ": " + DisplayType(function.m_Result);
    }
    if (!function.m_BorrowFrom.empty())
    {
        result += " from " + function.m_BorrowFrom;
        for (const auto& field : function.m_BorrowFromFields)
        {
            result += '.' + field;
        }
        for (const auto& name : function.m_BorrowFromMore)
        {
            result += ", ";
            result += name;
        }
    }
    return result;
}
auto CanImportName(const Unit& unit, const std::string& name) -> bool
{
    // Parser recovery can leave a partial import table. Never use that table
    // to decide that a new import is safe to insert.
    if (!unit.m_Source || unit.m_Source->m_Path.empty() || unit.m_ShippedStd || unit.m_Imports.contains(name) ||
        unit.m_ImportedSymbols.contains(name) ||
        std::ranges::any_of(unit.m_Source->m_Diagnostics,
                            [](const Diagnostic& diagnostic)
                            {
                                return diagnostic.m_Code.starts_with("E000");
                            }))
    {
        return false;
    }
    const auto& module = unit.m_Module;
    const auto k_Declares = [&](const auto& item)
    {
        return item.m_Name == name;
    };
    return !std::ranges::any_of(module.m_Structures, k_Declares) &&
           !std::ranges::any_of(module.m_Enumerations, k_Declares) &&
           !std::ranges::any_of(module.m_Interfaces, k_Declares) &&
           !std::ranges::any_of(module.m_Aliases, k_Declares) && !std::ranges::any_of(module.m_Constants, k_Declares) &&
           !std::ranges::any_of(module.m_Globals, k_Declares) && !std::ranges::any_of(module.m_Functions, k_Declares);
}
auto ImportPosition(const std::string& text, size_t lastImportEnd) -> ImportInsertion
{
    const auto k_Lf = text.find('\n');
    const bool k_Crlf = k_Lf != std::string::npos && k_Lf && text[k_Lf - 1] == '\r';
    size_t at = lastImportEnd;
    if (!at || at > text.size() || text[at - 1] != ';')
    {
        const auto k_Path = ModuleDeclarationPath(text);
        if (k_Path.empty())
        {
            return {0, true, k_Crlf};
        }
        const size_t k_End = SkipPathTrivia(text, k_Path.back().m_End, text.size());
        if (k_End == text.size() || text[k_End] != ';')
        {
            return {0, true, k_Crlf};
        }
        at = k_End + 1;
    }
    // Keep a trailing line comment with the declaration. A block comment
    // may span several lines, so insert before it instead of editing its body.
    const auto k_Next = text.find_first_not_of(" \t\r", at);
    if (k_Next != std::string::npos && text[k_Next] != '\n' && text.compare(k_Next, 2, "//") != 0)
    {
        return {at, false, k_Crlf, true};
    }
    const auto k_End = text.find('\n', at);
    if (k_End == std::string::npos)
    {
        return {text.size(), false, k_Crlf};
    }
    return {k_End && text[k_End - 1] == '\r' ? k_End - 1 : k_End, false, k_Crlf};
}
namespace
{
auto Described(const Unit& owner, SymbolReference::Kind kind, Span declaration, std::string detail,
               bool publicSymbol = false) -> SymbolReference
{
    SymbolReference result;
    result.m_Kind = kind;
    result.m_Target = owner.m_Source->m_Path;
    result.m_Declaration = declaration;
    result.m_Detail = std::move(detail);
    result.m_PublicSymbol = publicSymbol;
    return result;
}
auto FirstOr(const std::vector<Span>& names, Span fallback, bool last = false) -> Span
{
    if (names.empty())
    {
        return fallback;
    }
    return last ? names.back() : names.front();
}
} // namespace
auto Describe(const Unit& owner, const Function& function) -> SymbolReference
{
    const auto k_Names = KeywordPath(owner.m_Source->m_Text, function.m_Span, "fn");
    const bool k_Method = function.m_Name.find('.') != std::string::npos;
    return Described(owner, k_Method ? SymbolReference::Kind::Method : SymbolReference::Kind::Function,
                     FirstOr(k_Names, function.m_Span, true),
                     ModuleLine(owner.m_Module) +
                         DisplayFunction(function, owner.m_Source ? std::string_view(owner.m_Source->m_Text)
                                                                  : std::string_view{}),
                     function.m_PublicSymbol);
}
auto Describe(const Unit& owner, const Structure& structure) -> SymbolReference
{
    const auto k_Names = KeywordPath(owner.m_Source->m_Text, structure.m_Span, "struct");
    return Described(owner, SymbolReference::Kind::Structure, FirstOr(k_Names, structure.m_Span),
                     ModuleLine(owner.m_Module) + (structure.m_PublicSymbol ? "pub " : "") +
                         (structure.m_Linear ? "linear " : "") + (structure.m_RefStruct ? "ref struct " : "struct ") +
                         structure.m_Name,
                     structure.m_PublicSymbol);
}
auto Describe(const Unit& owner, const Structure& structure, const Field& field) -> SymbolReference
{
    auto const k_Span = IdentifierSpan(owner.m_Source->m_Text, field.m_Span, field.m_Name);
    return Described(owner, SymbolReference::Kind::Field, k_Span.m_End ? k_Span : field.m_Span,
                     structure.m_Name + '.' + DisplayField(field), field.m_PublicSymbol);
}
auto Describe(const Unit& owner, const Enumeration& enumeration) -> SymbolReference
{
    const auto k_Names = KeywordPath(owner.m_Source->m_Text, enumeration.m_Span, "enum");
    std::string detail = ModuleLine(owner.m_Module) + (enumeration.m_PublicSymbol ? "pub " : "") +
                         (enumeration.m_Linear ? "linear " : "") + (enumeration.m_RefEnum ? "ref enum " : "enum ") +
                         enumeration.m_Name;
    if (enumeration.HasBackingInt())
    {
        detail += ": " + DisplayType(*enumeration.m_ReprType);
    }
    return Described(owner, SymbolReference::Kind::Enumeration, FirstOr(k_Names, enumeration.m_Span), std::move(detail),
                     enumeration.m_PublicSymbol);
}
auto Describe(const Unit& owner, const Enumeration& enumeration, size_t variant) -> SymbolReference
{
    const auto& selected = enumeration.m_Variants.at(variant);
    auto const k_Span = IdentifierSpan(owner.m_Source->m_Text, selected.m_Span, selected.m_Name);
    return Described(owner, SymbolReference::Kind::Variant, k_Span.m_End ? k_Span : selected.m_Span,
                     ModuleLine(owner.m_Module) + DisplayVariant(enumeration, selected));
}
auto Describe(const Unit& owner, const Constant& constant) -> SymbolReference
{
    const auto k_Names = KeywordPath(owner.m_Source->m_Text, constant.m_Span, "const");
    return Described(owner, SymbolReference::Kind::Constant, FirstOr(k_Names, constant.m_Span),
                     ModuleLine(owner.m_Module) + (constant.m_PublicSymbol ? "pub " : "") + "const " + constant.m_Name +
                         ": " + DisplayType(constant.m_Type),
                     constant.m_PublicSymbol);
}
auto Describe(const Unit& owner, const TypeAlias& alias) -> SymbolReference
{
    const auto k_Names = KeywordPath(owner.m_Source->m_Text, alias.m_Span, "type");
    auto detail = ModuleLine(owner.m_Module) + (alias.m_PublicSymbol ? "pub " : "") + "type " + alias.m_Name;
    // A placeholder (D227) kept only the name: nothing was written to show.
    if (!alias.m_Placeholder)
    {
        const auto k_Written = DisplayType(alias.m_Target);
        detail += " = " + k_Written;
        if (alias.m_Resolved)
        {
            const auto k_Resolved = DisplayType(*alias.m_Resolved);
            if (k_Resolved != k_Written)
            {
                detail += "\n// resolves to " + k_Resolved;
            }
        }
    }
    return Described(owner, SymbolReference::Kind::Alias, FirstOr(k_Names, alias.m_Span), std::move(detail),
                     alias.m_PublicSymbol);
}
auto DescribeModule(const Unit& owner) -> SymbolReference
{
    const auto& text = owner.m_Source->m_Text;
    const auto k_Names = KeywordPath(text, {0, text.size()}, "module");
    const Span k_Declared = k_Names.empty() ? Span{} : Span{k_Names.front().m_Start, k_Names.back().m_End};
    return Described(owner, SymbolReference::Kind::Module, k_Declared, "module " + DisplayName(owner.m_Module.m_Name));
}
void IndexDeclarations(const Program& program, size_t unit, ResolutionIndex& index)
{
    const auto& resolvedUnit = *program.m_Units.at(unit);
    const auto& path = resolvedUnit.m_Source->m_Path;
    const auto& module = resolvedUnit.m_Module;
    auto const k_Add = [&](SymbolReference reference)
    {
        if (reference.m_Declaration.m_End > reference.m_Declaration.m_Start)
        {
            reference.m_File = path;
            reference.m_Span = reference.m_Declaration;
            index.m_References.push_back(std::move(reference));
        }
    };
    for (const auto& function : module.m_Functions)
    {
        if (function.m_DestructorTarget.empty())
        {
            k_Add(Describe(resolvedUnit, function));
        }
        for (const auto& parameter : function.m_Parameters)
        {
            k_Add(Described(resolvedUnit, SymbolReference::Kind::Local, parameter.m_Span,
                            std::string(parameter.m_MutableBinding ? "var " : "let ") + parameter.m_Name + ": " +
                                DisplayType(parameter.m_Type)));
        }
    }
    for (const auto& structure : module.m_Structures)
    {
        k_Add(Describe(resolvedUnit, structure));
        for (const auto& field : structure.m_Fields)
        {
            k_Add(Describe(resolvedUnit, structure, field));
        }
    }
    for (const auto& enumeration : module.m_Enumerations)
    {
        k_Add(Describe(resolvedUnit, enumeration));
        for (size_t i = 0; i < enumeration.m_Variants.size(); ++i)
        {
            k_Add(Describe(resolvedUnit, enumeration, i));
        }
    }
    for (const auto& constant : module.m_Constants)
    {
        k_Add(Describe(resolvedUnit, constant));
    }
    for (const auto& alias : module.m_Aliases)
    {
        k_Add(Describe(resolvedUnit, alias));
    }
    // Imports link each path segment to the identity selected by the module loader.
    const auto& text = resolvedUnit.m_Source->m_Text;
    for (const auto& import : module.m_Imports)
    {
        auto segments = KeywordPath(text, import.m_Span, "import");
        if (segments.empty())
        {
            // D1104: a grouped item's span holds only its own path (`b::Y as Z` of
            // `import a::{X, b::Y as Z};`), no keyword.
            segments = PathSpans(text, import.m_Span.m_Start, import.m_Span.m_End);
        }
        if (segments.empty())
        {
            continue;
        }
        std::optional<SymbolReference> target;
        if (auto const k_Found = resolvedUnit.m_ImportedSymbols.find(import.m_Alias);
            k_Found != resolvedUnit.m_ImportedSymbols.end())
        {
            const auto& symbol = k_Found->second;
            const auto& defining = *program.m_Units.at(symbol.m_Unit);
            for (const auto& function : defining.m_Module.m_Functions)
            {
                if (function.m_Name == symbol.m_Name)
                {
                    target = Describe(defining, function);
                }
            }
            for (const auto& structure : defining.m_Module.m_Structures)
            {
                if (structure.m_Name == symbol.m_Name)
                {
                    target = Describe(defining, structure);
                }
            }
            for (const auto& enumeration : defining.m_Module.m_Enumerations)
            {
                if (enumeration.m_Name == symbol.m_Name)
                {
                    target = Describe(defining, enumeration);
                }
            }
            for (const auto& constant : defining.m_Module.m_Constants)
            {
                if (constant.m_Name == symbol.m_Name)
                {
                    target = Describe(defining, constant);
                }
            }
            for (const auto& alias : defining.m_Module.m_Aliases)
            {
                if (alias.m_Name == symbol.m_Name)
                {
                    target = Describe(defining, alias);
                }
            }
        }
        else if (auto const k_ModuleFound = resolvedUnit.m_Imports.find(import.m_Alias);
                 k_ModuleFound != resolvedUnit.m_Imports.end())
        {
            target = DescribeModule(*program.m_Units.at(k_ModuleFound->second));
        }
        else if (auto const k_Builtin = resolvedUnit.m_BuiltinTypes.find(import.m_Alias);
                 k_Builtin != resolvedUnit.m_BuiltinTypes.end())
        {
            // StringView slice 3: a type import the loader maps to a std lang item struct
            // (`std::string::StringView` -> std.string.view) links to its declaration.
            if (const auto* declaration = program.LangStruct(k_Builtin->second))
            {
                for (const auto& defining : program.m_Units)
                {
                    if (defining->m_Module.m_Name == declaration->m_ModuleName)
                    {
                        target = Describe(*defining, *declaration);
                        break;
                    }
                }
            }
        }
        if (!target)
        {
            continue;
        }
        target->m_File = path;
        target->m_Span = segments.back();
        index.m_References.push_back(*target);
        const auto k_Alias = IdentifierSpan(text, {segments.back().m_End, import.m_Span.m_End}, import.m_Alias);
        if (k_Alias.m_End > k_Alias.m_Start)
        {
            target->m_Span = k_Alias;
            target->m_Detail = "import alias " + import.m_Alias + " =\n" + target->m_Detail;
            index.m_References.push_back(*target);
        }
    }
}
} // namespace Agni
