#include "sema/LookupDiagnostics.hpp"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "DiagnosticRules.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "ImportInsertion.hpp"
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

namespace Agni
{

namespace
{
// AX (D-C250): a type name other languages use -> a note naming the Agni
// spelling, or null.
auto ForeignTypeNote(std::string_view name) -> const char*
{
    if (name == "Vec")
    {
        return "Agni's growable list is `std::collection::ArrayList<T>` "
               "(`ArrayList<T>.new()`)";
    }
    if (name == "str" || name == "String")
    {
        return "text views are `StringView`; owned text is `std::string::String` "
               "(import it)";
    }
    if (name == "Box")
    {
        return "an owning heap pointer is `own T`, made with `new T { .. }`";
    }
    if (name == "Option")
    {
        return "an optional is `T?`: `null`, `v ?? fallback`, `if let x = v { .. "
               "}`";
    }
    return nullptr;
}
// Suggest the public facade, so callers need not depend on its internal
// modules.
auto ImportFacade(std::string_view name, bool type) -> std::string_view
{
    if (type && (name == "ArrayList" || name == "Map" || name == "Set" || name == "OrderedMap" ||
                 name == "OrderedSet" || name == "InlineList" || name == "SmallList"))
    {
        return "std::collection";
    }
    if (type && StringImportName(name))
    {
        return "std::string";
    }
    // Layout queries work without imports. Only suggest a facade for a direct
    // zeroed<T>() call; a builtin cannot be taken as a function value.
    return !type && name == "zeroed" ? "std::memory" : "";
}
auto FacadeImport(const Program& program, const Unit& unit, const std::string& name, std::string_view facade, Span span)
    -> std::optional<ReviewedFix>
{
    const auto& source = *unit.m_Source;
    if (!program.m_CheckIndex || !CanImportName(unit, name))
    {
        return std::nullopt;
    }
    std::string path(facade);
    path += "::" + name;
    size_t last = 0;
    for (const auto& item : unit.m_Module.m_Imports)
    {
        if (item.m_Alias == name || (item.m_Path.starts_with("std.") && item.m_Path.ends_with("." + name)))
        {
            return std::nullopt;
        }
        last = std::max(last, item.m_Span.m_End);
    }
    const auto k_Where = ImportPosition(source.m_Text, last);
    if (k_Where.m_Top || k_Where.m_At > span.m_Start)
    {
        return std::nullopt;
    }
    return ReviewedFix{"Import " + path,
                       source.m_Path,
                       program.m_CheckIndex->EditHash(source),
                       {{{k_Where.m_At, k_Where.m_At}, k_Where.Line("import " + path + ';')}}};
}

} // namespace
// The editor searches for workspace candidates by this name, independently
// of whether the compiler knows a standard library facade for it.
auto MissingName(const Source& source, DiagnosticRules::Rule rule, const std::string& name, Span span,
                 std::string message, std::string operation) -> Diagnostic
{
    auto diagnostic = DiagnosticRules::Error(source, rule, span, std::move(message), std::move(operation),
                                             "Check the spelling and scope of this name. Import a public declaration "
                                             "before using it.");
    if (diagnostic.m_Facts)
    {
        auto& facts = *diagnostic.m_Facts;
        facts.m_Place = name;
        if (const auto k_Path = ModuleDeclarationPath(source.m_Text); !k_Path.empty())
        {
            facts.m_Origin.push_back({"scope", source.Locate({k_Path.front().m_Start, k_Path.back().m_End}),
                                      "this module sets the scope for imports"});
        }
    }
    return diagnostic;
}
// Type annotations may carry only the enclosing parameter's span. The first
// argument anchors the written name, even for nested or qualified types.
auto GenericNameSpan(const Source& source, const std::string& path, const TypeArguments& args, Span fallback) -> Span
{
    if (args.empty() || args.front().m_Resolved)
    {
        return fallback;
    }
    const auto k_Before = args.front().m_Span.m_Start;
    const auto k_Name = path.substr(path.rfind('.') + 1);
    auto at = IdentifierBefore(source.m_Text, k_Before, '<');
    if (!at.m_End || source.m_Text.compare(at.m_Start, at.m_End - at.m_Start, k_Name) != 0)
    {
        // Comments between the name and the argument can interrupt the backwards
        // scan.
        at = IdentifierSpan(source.m_Text, {fallback.m_Start, k_Before}, k_Name);
    }
    return at.m_End ? at : fallback;
}
auto GenericPath(const Expr& e) -> std::string
{
    return e.m_TypeArgsOnType ? e.m_Text.substr(0, e.m_Text.rfind('.')) : e.m_Text;
}
auto GenericNameSpan(const Source& source, const Expr& e) -> Span
{
    return GenericNameSpan(source, GenericPath(e), *e.m_TypeArgs, e.m_Span);
}
// After lookup fails, spelling can suggest an import but cannot establish a
// lang item.
auto StringImportName(std::string_view name) -> bool
{
    return name == "String" || name == LangItemSpec(LangItem::StringView).Name();
}
void FailLookup(const Program& program, const Unit& unit, const std::string& name, Span span, MissingLookup lookup,
                const std::string& written)
{
    Source* sourcePtr = ActiveUnitSource(unit);
    if (!sourcePtr)
    {
        return;
    }
    auto& source = *sourcePtr;
    const bool k_Type = lookup == MissingLookup::Type;
    const auto k_Facade = lookup == MissingLookup::Function ? std::string_view{} : ImportFacade(name, k_Type);
    std::string message = k_Type ? "unknown type '" : "unknown function '";
    message += name + "'";
    if (!k_Type && lookup == MissingLookup::Function)
    {
        if (const auto k_Imp = unit.m_Imports.find(name);
            k_Imp != unit.m_Imports.end() && k_Imp->second < program.m_Units.size() && program.m_Units[k_Imp->second])
        {
            const Unit& mod = *program.m_Units[k_Imp->second];
            bool hasSameName = false;
            for (const auto& fn : mod.m_Module.m_Functions)
            {
                if (fn.m_Name == name && fn.m_PublicSymbol && (!fn.m_PackageOnly || SamePackage(mod, unit)))
                {
                    hasSameName = true;
                    break;
                }
            }
            if (!hasSameName)
            {
                if (const auto k_Sym = mod.m_ImportedSymbols.find(name);
                    k_Sym != mod.m_ImportedSymbols.end() && k_Sym->second.m_Reexported &&
                    k_Sym->second.m_Kind == Unit::ImportedSymbol::Kind::Function)
                {
                    hasSameName = true;
                }
            }
            if (hasSameName)
            {
                message += ": '" + name + "' is an imported module; call '" + name + "::" + name + "(...)'";
            }
            else
            {
                message +=
                    ": '" + name + "' is an imported module; qualify a function inside it as '" + name + "::<fn>(...)'";
            }
        }
    }
    if (!k_Facade.empty())
    {
        message += ": import it with `import " + std::string(k_Facade) + "::" + name + ";`";
        if (name == LangItemSpec(LangItem::StringView).Name())
        {
            message += " (string literals need no import)";
        }
    }
    auto diagnostic = MissingName(source, k_Type ? DiagnosticRules::k_UnknownType : DiagnosticRules::k_UnknownFunction,
                                  written.empty() ? name : written, span, std::move(message),
                                  k_Type ? "resolve-type" : "resolve-function");
    if (k_Type && k_Facade.empty())
    {
        if (const char* note = ForeignTypeNote(name))
        {
            diagnostic.m_Related.emplace_back(source.Locate(span), note);
        }
    }
    if (!k_Facade.empty() && (written.empty() || written == name) && diagnostic.m_Facts)
    {
        if (auto fix = FacadeImport(program, unit, name, k_Facade, span))
        {
            diagnostic.m_Facts->m_Reviews.push_back(std::move(*fix));
        }
    }
    RecordThreadStop(source, std::move(diagnostic));
}

} // namespace Agni
