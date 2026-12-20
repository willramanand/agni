// Editor resolution support: precise identifier spans and declaration rendering.
// The checker records use sites through these helpers; diagnostics can also render generated types.
#include "analysis/Resolution.hpp"

#include "analysis/ResolutionIndex.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "import_insertion.hpp"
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
#include <utility>
#include <vector>

namespace Agni {
namespace {
std::string display_field(const Field& field) {
    return std::string(field.m_PublicSymbol ? "pub " : "") + field.m_Name + ": " +
           DisplayType(field.m_Type);
}
std::string format_wide(Wide n) {
    if (n == 0) {
        return "0";
    }
    const bool negative = n < 0;
    if (negative) {
        n = -n;
    }
    std::string out;
    while (n > 0) {
        out += static_cast<char>('0' + static_cast<int>(n % 10));
        n /= 10;
    }
    if (negative) {
        out += '-';
    }
    std::reverse(out.begin(), out.end());
    return out;
}
std::string display_variant(const Enumeration& enumeration, const Variant& variant) {
    std::string result = enumeration.m_Name + '.' + variant.m_Name;
    if (!variant.m_Fields.empty()) {
        result += " { ";
        for (size_t i = 0; i < variant.m_Fields.size(); ++i) {
            result += (i ? ", " : "") + display_field(variant.m_Fields[i]);
        }
        result += " }";
    } else if (enumeration.HasBackingInt() && variant.m_HasDiscriminant) {
        result += " = " + format_wide(variant.m_DiscriminantValue);
    }
    return result;
}
std::string module_line(const Module& module) {
    return "module " + DisplayName(module.m_Name) + '\n';
}
} // namespace
std::string DisplayFunction(const Function& function) {
    std::string result = function.m_PublicSymbol ? "pub " : "";
    result += function.m_UnsafeFunction ? "unsafe fn " : "fn ";
    result +=
        function.m_DestructorTarget.empty() ? function.m_Name : "drop " + function.m_DestructorTarget;
    result += '(';
    for (size_t i = 0; i < function.m_Parameters.size(); ++i) {
        const auto& parameter = function.m_Parameters[i];
        result += (i ? ", " : "") + std::string(parameter.m_Params ? "params " : "") +
                  std::string(parameter.m_Pinning ? "pin " : "") +
                  std::string(parameter.m_MutableBinding ? "var " : "") + parameter.m_Name + ": " +
                  DisplayType(parameter.m_Type);
    }
    result += ')';
    if (function.m_NeverResult) {
        result += ": never"; // H2.1d rewrites the result to void; show the spelling
    } else if (function.m_Result.m_Form == Type::Form::Result) {
        if (function.m_Result.m_Element->m_Name != "void") {
            result += ": " + DisplayType(*function.m_Result.m_Element);
        }
        result += " fails " + DisplayType(*function.m_Result.m_Error);
    } else if (function.m_Result.m_Name != "void") {
        result += ": " + DisplayType(function.m_Result);
    }
    if (!function.m_BorrowFrom.empty()) {
        result += " from " + function.m_BorrowFrom;
        for (const auto& field : function.m_BorrowFromFields) {
            result += '.' + field;
        }
        for (const auto& name : function.m_BorrowFromMore) {
            result += ", ";
            result += name;
        }
    }
    return result;
}
bool can_import_name(const Unit& unit, const std::string& name) {
    // Parser recovery can leave a partial import table. Never use that table
    // to decide that a new import is safe to insert.
    if (!unit.m_Source || unit.m_Source->m_Path.empty() || unit.m_ShippedStd ||
        unit.m_Imports.contains(name) || unit.m_ImportedSymbols.contains(name) ||
        std::ranges::any_of(unit.m_Source->m_Diagnostics, [](const Diagnostic& diagnostic) {
            return diagnostic.m_Code.starts_with("E000");
        })) {
        return false;
    }
    const auto& module = unit.m_Module;
    const auto declares = [&](const auto& item) { return item.m_Name == name; };
    return !std::ranges::any_of(module.m_Structures, declares) &&
           !std::ranges::any_of(module.m_Enumerations, declares) &&
           !std::ranges::any_of(module.m_Interfaces, declares) &&
           !std::ranges::any_of(module.m_Aliases, declares) &&
           !std::ranges::any_of(module.m_Constants, declares) &&
           !std::ranges::any_of(module.m_Globals, declares) &&
           !std::ranges::any_of(module.m_Functions, declares);
}
ImportInsertion import_position(const std::string& text, size_t last_import_end) {
    const auto lf = text.find('\n');
    const bool crlf = lf != std::string::npos && lf && text[lf - 1] == '\r';
    size_t at = last_import_end;
    if (!at || at > text.size() || text[at - 1] != ';') {
        const auto path = ModuleDeclarationPath(text);
        if (path.empty()) {
            return {0, true, crlf};
        }
        const size_t end = SkipPathTrivia(text, path.back().m_End, text.size());
        if (end == text.size() || text[end] != ';') {
            return {0, true, crlf};
        }
        at = end + 1;
    }
    // Keep a trailing line comment with the declaration. A block comment
    // may span several lines, so insert before it instead of editing its body.
    const auto next = text.find_first_not_of(" \t\r", at);
    if (next != std::string::npos && text[next] != '\n' && text.compare(next, 2, "//") != 0) {
        return {at, false, crlf, true};
    }
    const auto end = text.find('\n', at);
    if (end == std::string::npos) {
        return {text.size(), false, crlf};
    }
    return {end && text[end - 1] == '\r' ? end - 1 : end, false, crlf};
}
namespace {
SymbolReference described(const Unit& owner, SymbolReference::Kind kind, Span declaration,
                          std::string detail, bool public_symbol = false) {
    SymbolReference result;
    result.m_Kind = kind;
    result.m_Target = owner.m_Source->m_Path;
    result.m_Declaration = declaration;
    result.m_Detail = std::move(detail);
    result.m_PublicSymbol = public_symbol;
    return result;
}
Span first_or(const std::vector<Span>& names, Span fallback, bool last = false) {
    if (names.empty()) {
        return fallback;
    }
    return last ? names.back() : names.front();
}
} // namespace
SymbolReference Describe(const Unit& owner, const Function& function) {
    const auto names = KeywordPath(owner.m_Source->m_Text, function.m_Span, "fn");
    const bool method = function.m_Name.find('.') != std::string::npos;
    return described(owner, method ? SymbolReference::Kind::Method : SymbolReference::Kind::Function,
                     first_or(names, function.m_Span, true),
                     module_line(owner.m_Module) + DisplayFunction(function),
                     function.m_PublicSymbol);
}
SymbolReference Describe(const Unit& owner, const Structure& structure) {
    const auto names = KeywordPath(owner.m_Source->m_Text, structure.m_Span, "struct");
    return described(owner, SymbolReference::Kind::Structure, first_or(names, structure.m_Span),
                     module_line(owner.m_Module) + (structure.m_PublicSymbol ? "pub " : "") +
                         (structure.m_Linear ? "linear " : "") +
                         (structure.m_RefStruct ? "ref struct " : "struct ") + structure.m_Name,
                     structure.m_PublicSymbol);
}
SymbolReference Describe(const Unit& owner, const Structure& structure, const Field& field) {
    auto span = IdentifierSpan(owner.m_Source->m_Text, field.m_Span, field.m_Name);
    return described(owner, SymbolReference::Kind::Field, span.m_End ? span : field.m_Span,
                     structure.m_Name + '.' + display_field(field), field.m_PublicSymbol);
}
SymbolReference Describe(const Unit& owner, const Enumeration& enumeration) {
    const auto names = KeywordPath(owner.m_Source->m_Text, enumeration.m_Span, "enum");
    std::string detail = module_line(owner.m_Module) + (enumeration.m_PublicSymbol ? "pub " : "") +
                         (enumeration.m_Linear ? "linear " : "") +
                         (enumeration.m_RefEnum ? "ref enum " : "enum ") + enumeration.m_Name;
    if (enumeration.HasBackingInt()) {
        detail += ": " + DisplayType(*enumeration.m_ReprType);
    }
    return described(owner, SymbolReference::Kind::Enumeration, first_or(names, enumeration.m_Span),
                     std::move(detail), enumeration.m_PublicSymbol);
}
SymbolReference Describe(const Unit& owner, const Enumeration& enumeration, size_t variant) {
    const auto& selected = enumeration.m_Variants.at(variant);
    auto span = IdentifierSpan(owner.m_Source->m_Text, selected.m_Span, selected.m_Name);
    return described(owner, SymbolReference::Kind::Variant, span.m_End ? span : selected.m_Span,
                     module_line(owner.m_Module) + display_variant(enumeration, selected));
}
SymbolReference Describe(const Unit& owner, const Constant& constant) {
    const auto names = KeywordPath(owner.m_Source->m_Text, constant.m_Span, "const");
    return described(owner, SymbolReference::Kind::Constant, first_or(names, constant.m_Span),
                     module_line(owner.m_Module) + (constant.m_PublicSymbol ? "pub " : "") + "const " +
                         constant.m_Name + ": " + DisplayType(constant.m_Type),
                     constant.m_PublicSymbol);
}
SymbolReference Describe(const Unit& owner, const TypeAlias& alias) {
    const auto names = KeywordPath(owner.m_Source->m_Text, alias.m_Span, "type");
    auto detail =
        module_line(owner.m_Module) + (alias.m_PublicSymbol ? "pub " : "") + "type " + alias.m_Name;
    // A placeholder (D227) kept only the name: nothing was written to show.
    if (!alias.m_Placeholder) {
        const auto written = DisplayType(alias.m_Target);
        detail += " = " + written;
        if (alias.m_Resolved) {
            const auto resolved = DisplayType(*alias.m_Resolved);
            if (resolved != written) {
                detail += "\n// resolves to " + resolved;
            }
        }
    }
    return described(owner, SymbolReference::Kind::Alias, first_or(names, alias.m_Span), std::move(detail),
                     alias.m_PublicSymbol);
}
SymbolReference DescribeModule(const Unit& owner) {
    const auto& text = owner.m_Source->m_Text;
    const auto names = KeywordPath(text, {0, text.size()}, "module");
    const Span declared = names.empty() ? Span{} : Span{names.front().m_Start, names.back().m_End};
    return described(owner, SymbolReference::Kind::Module, declared,
                     "module " + DisplayName(owner.m_Module.m_Name));
}
void IndexDeclarations(const Program& program, size_t unit_index, ResolutionIndex& index) {
    const auto& unit = *program.m_Units.at(unit_index);
    const auto& path = unit.m_Source->m_Path;
    const auto& module = unit.m_Module;
    auto add = [&](SymbolReference reference) {
        if (reference.m_Declaration.m_End > reference.m_Declaration.m_Start) {
            reference.m_File = path;
            reference.m_Span = reference.m_Declaration;
            index.m_References.push_back(std::move(reference));
        }
    };
    for (const auto& function : module.m_Functions) {
        if (function.m_DestructorTarget.empty()) {
            add(Describe(unit, function));
        }
        for (const auto& parameter : function.m_Parameters) {
            add(described(unit, SymbolReference::Kind::Local, parameter.m_Span,
                          std::string(parameter.m_MutableBinding ? "var " : "let ") +
                              parameter.m_Name + ": " + DisplayType(parameter.m_Type)));
        }
    }
    for (const auto& structure : module.m_Structures) {
        add(Describe(unit, structure));
        for (const auto& field : structure.m_Fields) {
            add(Describe(unit, structure, field));
        }
    }
    for (const auto& enumeration : module.m_Enumerations) {
        add(Describe(unit, enumeration));
        for (size_t i = 0; i < enumeration.m_Variants.size(); ++i) {
            add(Describe(unit, enumeration, i));
        }
    }
    for (const auto& constant : module.m_Constants) {
        add(Describe(unit, constant));
    }
    for (const auto& alias : module.m_Aliases) {
        add(Describe(unit, alias));
    }
    // Imports link each path segment to the identity selected by the module loader.
    const auto& text = unit.m_Source->m_Text;
    for (const auto& import : module.m_Imports) {
        auto segments = KeywordPath(text, import.m_Span, "import");
        if (segments.empty()) {
            // D1104: a grouped item's span holds only its own path (`b::Y as Z` of
            // `import a::{X, b::Y as Z};`), no keyword.
            segments = PathSpans(text, import.m_Span.m_Start, import.m_Span.m_End);
        }
        if (segments.empty()) {
            continue;
        }
        std::optional<SymbolReference> target;
        if (auto found = unit.m_ImportedSymbols.find(import.m_Alias);
            found != unit.m_ImportedSymbols.end()) {
            const auto& symbol = found->second;
            const auto& defining = *program.m_Units.at(symbol.m_Unit);
            for (const auto& function : defining.m_Module.m_Functions) {
                if (function.m_Name == symbol.m_Name) {
                    target = Describe(defining, function);
                }
            }
            for (const auto& structure : defining.m_Module.m_Structures) {
                if (structure.m_Name == symbol.m_Name) {
                    target = Describe(defining, structure);
                }
            }
            for (const auto& enumeration : defining.m_Module.m_Enumerations) {
                if (enumeration.m_Name == symbol.m_Name) {
                    target = Describe(defining, enumeration);
                }
            }
            for (const auto& constant : defining.m_Module.m_Constants) {
                if (constant.m_Name == symbol.m_Name) {
                    target = Describe(defining, constant);
                }
            }
            for (const auto& alias : defining.m_Module.m_Aliases) {
                if (alias.m_Name == symbol.m_Name) {
                    target = Describe(defining, alias);
                }
            }
        } else if (auto module_found = unit.m_Imports.find(import.m_Alias);
                   module_found != unit.m_Imports.end()) {
            target = DescribeModule(*program.m_Units.at(module_found->second));
        } else if (auto builtin = unit.m_BuiltinTypes.find(import.m_Alias);
                   builtin != unit.m_BuiltinTypes.end()) {
            // StringView slice 3: a type import the loader maps to a std lang item struct
            // (`std::string::StringView` -> std.string.view) links to its declaration.
            if (const auto* declaration = program.LangStruct(builtin->second)) {
                for (const auto& defining : program.m_Units) {
                    if (defining->m_Module.m_Name == declaration->m_ModuleName) {
                        target = Describe(*defining, *declaration);
                        break;
                    }
                }
            }
        }
        if (!target) {
            continue;
        }
        target->m_File = path;
        target->m_Span = segments.back();
        index.m_References.push_back(*target);
        const auto alias =
            IdentifierSpan(text, {segments.back().m_End, import.m_Span.m_End}, import.m_Alias);
        if (alias.m_End > alias.m_Start) {
            target->m_Span = alias;
            target->m_Detail = "import alias " + import.m_Alias + " =\n" + target->m_Detail;
            index.m_References.push_back(*target);
        }
    }
}
} // namespace Agni
