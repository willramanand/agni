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
    return std::string(field.public_symbol ? "pub " : "") + field.name + ": " +
           display_type(field.type);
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
    std::string result = enumeration.name + '.' + variant.name;
    if (!variant.fields.empty()) {
        result += " { ";
        for (size_t i = 0; i < variant.fields.size(); ++i) {
            result += (i ? ", " : "") + display_field(variant.fields[i]);
        }
        result += " }";
    } else if (enumeration.has_backing_int() && variant.has_discriminant) {
        result += " = " + format_wide(variant.discriminant_value);
    }
    return result;
}
std::string module_line(const Module& module) {
    return "module " + DisplayName(module.name) + '\n';
}
} // namespace
std::string display_function(const Function& function) {
    std::string result = function.public_symbol ? "pub " : "";
    result += function.unsafe_function ? "unsafe fn " : "fn ";
    result +=
        function.destructor_target.empty() ? function.name : "drop " + function.destructor_target;
    result += '(';
    for (size_t i = 0; i < function.parameters.size(); ++i) {
        const auto& parameter = function.parameters[i];
        result += (i ? ", " : "") + std::string(parameter.params ? "params " : "") +
                  std::string(parameter.pinning ? "pin " : "") +
                  std::string(parameter.mutable_binding ? "var " : "") + parameter.name + ": " +
                  display_type(parameter.type);
    }
    result += ')';
    if (function.never_result) {
        result += ": never"; // H2.1d rewrites the result to void; show the spelling
    } else if (function.result.form == Type::Result) {
        if (function.result.element->name != "void") {
            result += ": " + display_type(*function.result.element);
        }
        result += " fails " + display_type(*function.result.error);
    } else if (function.result.name != "void") {
        result += ": " + display_type(function.result);
    }
    if (!function.borrow_from.empty()) {
        result += " from " + function.borrow_from;
        for (const auto& field : function.borrow_from_fields) {
            result += '.' + field;
        }
        for (const auto& name : function.borrow_from_more) {
            result += ", ";
            result += name;
        }
    }
    return result;
}
bool can_import_name(const Unit& unit, const std::string& name) {
    // Parser recovery can leave a partial import table. Never use that table
    // to decide that a new import is safe to insert.
    if (!unit.source || unit.source->m_Path.empty() || unit.shipped_std ||
        unit.imports.contains(name) || unit.imported_symbols.contains(name) ||
        std::ranges::any_of(unit.source->m_Diagnostics, [](const Diagnostic& diagnostic) {
            return diagnostic.m_Code.starts_with("E000");
        })) {
        return false;
    }
    const auto& module = unit.module;
    const auto declares = [&](const auto& item) { return item.name == name; };
    return !std::ranges::any_of(module.structures, declares) &&
           !std::ranges::any_of(module.enumerations, declares) &&
           !std::ranges::any_of(module.interfaces, declares) &&
           !std::ranges::any_of(module.aliases, declares) &&
           !std::ranges::any_of(module.constants, declares) &&
           !std::ranges::any_of(module.globals, declares) &&
           !std::ranges::any_of(module.functions, declares);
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
    result.kind = kind;
    result.target = owner.source->m_Path;
    result.declaration = declaration;
    result.detail = std::move(detail);
    result.public_symbol = public_symbol;
    return result;
}
Span first_or(const std::vector<Span>& names, Span fallback, bool last = false) {
    if (names.empty()) {
        return fallback;
    }
    return last ? names.back() : names.front();
}
} // namespace
SymbolReference describe(const Unit& owner, const Function& function) {
    const auto names = KeywordPath(owner.source->m_Text, function.span, "fn");
    const bool method = function.name.find('.') != std::string::npos;
    return described(owner, method ? SymbolReference::Method : SymbolReference::Function,
                     first_or(names, function.span, true),
                     module_line(owner.module) + display_function(function),
                     function.public_symbol);
}
SymbolReference describe(const Unit& owner, const Structure& structure) {
    const auto names = KeywordPath(owner.source->m_Text, structure.span, "struct");
    return described(owner, SymbolReference::Structure, first_or(names, structure.span),
                     module_line(owner.module) + (structure.public_symbol ? "pub " : "") +
                         (structure.linear ? "linear " : "") +
                         (structure.ref_struct ? "ref struct " : "struct ") + structure.name,
                     structure.public_symbol);
}
SymbolReference describe(const Unit& owner, const Structure& structure, const Field& field) {
    auto span = IdentifierSpan(owner.source->m_Text, field.span, field.name);
    return described(owner, SymbolReference::Field, span.m_End ? span : field.span,
                     structure.name + '.' + display_field(field), field.public_symbol);
}
SymbolReference describe(const Unit& owner, const Enumeration& enumeration) {
    const auto names = KeywordPath(owner.source->m_Text, enumeration.span, "enum");
    std::string detail = module_line(owner.module) + (enumeration.public_symbol ? "pub " : "") +
                         (enumeration.linear ? "linear " : "") +
                         (enumeration.ref_enum ? "ref enum " : "enum ") + enumeration.name;
    if (enumeration.has_backing_int()) {
        detail += ": " + display_type(*enumeration.repr_type);
    }
    return described(owner, SymbolReference::Enumeration, first_or(names, enumeration.span),
                     std::move(detail), enumeration.public_symbol);
}
SymbolReference describe(const Unit& owner, const Enumeration& enumeration, size_t variant) {
    const auto& selected = enumeration.variants.at(variant);
    auto span = IdentifierSpan(owner.source->m_Text, selected.span, selected.name);
    return described(owner, SymbolReference::Variant, span.m_End ? span : selected.span,
                     module_line(owner.module) + display_variant(enumeration, selected));
}
SymbolReference describe(const Unit& owner, const Constant& constant) {
    const auto names = KeywordPath(owner.source->m_Text, constant.span, "const");
    return described(owner, SymbolReference::Constant, first_or(names, constant.span),
                     module_line(owner.module) + (constant.public_symbol ? "pub " : "") + "const " +
                         constant.name + ": " + display_type(constant.type),
                     constant.public_symbol);
}
SymbolReference describe(const Unit& owner, const TypeAlias& alias) {
    const auto names = KeywordPath(owner.source->m_Text, alias.span, "type");
    auto detail =
        module_line(owner.module) + (alias.public_symbol ? "pub " : "") + "type " + alias.name;
    // A placeholder (D227) kept only the name: nothing was written to show.
    if (!alias.placeholder) {
        const auto written = display_type(alias.target);
        detail += " = " + written;
        if (alias.resolved) {
            const auto resolved = display_type(*alias.resolved);
            if (resolved != written) {
                detail += "\n// resolves to " + resolved;
            }
        }
    }
    return described(owner, SymbolReference::Alias, first_or(names, alias.span), std::move(detail),
                     alias.public_symbol);
}
SymbolReference describe_module(const Unit& owner) {
    const auto& text = owner.source->m_Text;
    const auto names = KeywordPath(text, {0, text.size()}, "module");
    const Span declared = names.empty() ? Span{} : Span{names.front().m_Start, names.back().m_End};
    return described(owner, SymbolReference::Module, declared,
                     "module " + DisplayName(owner.module.name));
}
void index_declarations(const Program& program, size_t unit_index, ResolutionIndex& index) {
    const auto& unit = *program.units.at(unit_index);
    const auto& path = unit.source->m_Path;
    const auto& module = unit.module;
    auto add = [&](SymbolReference reference) {
        if (reference.declaration.m_End > reference.declaration.m_Start) {
            reference.file = path;
            reference.span = reference.declaration;
            index.references.push_back(std::move(reference));
        }
    };
    for (const auto& function : module.functions) {
        if (function.destructor_target.empty()) {
            add(describe(unit, function));
        }
        for (const auto& parameter : function.parameters) {
            add(described(unit, SymbolReference::Local, parameter.span,
                          std::string(parameter.mutable_binding ? "var " : "let ") +
                              parameter.name + ": " + display_type(parameter.type)));
        }
    }
    for (const auto& structure : module.structures) {
        add(describe(unit, structure));
        for (const auto& field : structure.fields) {
            add(describe(unit, structure, field));
        }
    }
    for (const auto& enumeration : module.enumerations) {
        add(describe(unit, enumeration));
        for (size_t i = 0; i < enumeration.variants.size(); ++i) {
            add(describe(unit, enumeration, i));
        }
    }
    for (const auto& constant : module.constants) {
        add(describe(unit, constant));
    }
    for (const auto& alias : module.aliases) {
        add(describe(unit, alias));
    }
    // Imports link each path segment to the identity selected by the module loader.
    const auto& text = unit.source->m_Text;
    for (const auto& import : module.imports) {
        auto segments = KeywordPath(text, import.span, "import");
        if (segments.empty()) {
            // D1104: a grouped item's span holds only its own path (`b::Y as Z` of
            // `import a::{X, b::Y as Z};`), no keyword.
            segments = PathSpans(text, import.span.m_Start, import.span.m_End);
        }
        if (segments.empty()) {
            continue;
        }
        std::optional<SymbolReference> target;
        if (auto found = unit.imported_symbols.find(import.alias);
            found != unit.imported_symbols.end()) {
            const auto& symbol = found->second;
            const auto& defining = *program.units.at(symbol.unit);
            for (const auto& function : defining.module.functions) {
                if (function.name == symbol.name) {
                    target = describe(defining, function);
                }
            }
            for (const auto& structure : defining.module.structures) {
                if (structure.name == symbol.name) {
                    target = describe(defining, structure);
                }
            }
            for (const auto& enumeration : defining.module.enumerations) {
                if (enumeration.name == symbol.name) {
                    target = describe(defining, enumeration);
                }
            }
            for (const auto& constant : defining.module.constants) {
                if (constant.name == symbol.name) {
                    target = describe(defining, constant);
                }
            }
            for (const auto& alias : defining.module.aliases) {
                if (alias.name == symbol.name) {
                    target = describe(defining, alias);
                }
            }
        } else if (auto module_found = unit.imports.find(import.alias);
                   module_found != unit.imports.end()) {
            target = describe_module(*program.units.at(module_found->second));
        } else if (auto builtin = unit.builtin_types.find(import.alias);
                   builtin != unit.builtin_types.end()) {
            // StringView slice 3: a type import the loader maps to a std lang item struct
            // (`std::string::StringView` -> std.string.view) links to its declaration.
            if (const auto* declaration = program.lang_struct(builtin->second)) {
                for (const auto& defining : program.units) {
                    if (defining->module.name == declaration->module_name) {
                        target = describe(*defining, *declaration);
                        break;
                    }
                }
            }
        }
        if (!target) {
            continue;
        }
        target->file = path;
        target->span = segments.back();
        index.references.push_back(*target);
        const auto alias =
            IdentifierSpan(text, {segments.back().m_End, import.span.m_End}, import.alias);
        if (alias.m_End > alias.m_Start) {
            target->span = alias;
            target->detail = "import alias " + import.alias + " =\n" + target->detail;
            index.references.push_back(*target);
        }
    }
}
} // namespace Agni
