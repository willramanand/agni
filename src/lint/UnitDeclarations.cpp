#include "lint/UnitDeclarations.hpp"

#include "DiagnosticRules.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "lint/SourceIndex.hpp"
#include "lint/UnitRules.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <initializer_list>
#include <iterator>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Agni
{
namespace
{

// D1105: W0922, an explicit `import` whose binding the module never names. Conservative (no
// false positives): a binding counts as used when its name appears as a word anywhere after
// the import header (bodies, types, comments and doc links, string and interpolation text,
// and every inactive `@target` block, which the check never saw), except right after a `.`
// (a member), or when a method resolved through the imported module (an impl or conformance
// statement there, `Unit::implicit_import_uses`). `pub import` re-exports are never flagged.
// The scan runs only when linting, so builds pay nothing.
void CollectLinkedModulesStmt(const Stmt* st, std::unordered_set<std::string_view>& out);

void CollectLinkedModulesExpr(const Expr* e, std::unordered_set<std::string_view>& out)
{
    if (!e)
    {
        return;
    }
    std::string_view link = e->m_LinkName.Str();
    for (const std::string_view k_Prefix : {"agni_fn_", "agni_const_", "agni_static_"})
    {
        if (link.starts_with(k_Prefix))
        {
            link.remove_prefix(k_Prefix.size());
            if (const size_t k_Dollar = link.find('$'); k_Dollar != std::string_view::npos)
            {
                out.insert(link.substr(0, k_Dollar));
            }
            break;
        }
    }
    CollectLinkedModulesExpr(e->m_Count.get(), out);
    CollectLinkedModulesExpr(e->m_UpdateBase.Get(), out);
    for (const auto& a : e->m_Args)
    {
        CollectLinkedModulesExpr(a.Get(), out);
    }
    for (const auto& arm : e->m_Arms)
    {
        if (arm)
        {
            CollectLinkedModulesExpr(arm->m_Guard.Get(), out);
            CollectLinkedModulesExpr(arm->m_Expr.Get(), out);
            CollectLinkedModulesStmt(arm->m_Body.Get(), out);
        }
    }
}

void CollectLinkedModulesStmt(const Stmt* st, std::unordered_set<std::string_view>& out)
{
    if (!st)
    {
        return;
    }
    CollectLinkedModulesExpr(st->m_Expr.Get(), out);
    CollectLinkedModulesExpr(st->m_Condition.Get(), out);
    CollectLinkedModulesExpr(st->m_Place.Get(), out);
    CollectLinkedModulesStmt(st->m_Init.Get(), out);
    CollectLinkedModulesStmt(st->m_Increment.Get(), out);
    CollectLinkedModulesStmt(st->m_Body.Get(), out);
    CollectLinkedModulesStmt(st->m_Otherwise.Get(), out);
    for (const auto& s : st->m_Statements)
    {
        CollectLinkedModulesStmt(s.Get(), out);
    }
}

// Adjacent parsed leaves belong to the same group only across plain whitespace
// and one comma. A nested group, an attribute or a comment breaks the run.
// Anchor removals on a named leaf so independent fixes never share a comma
// or empty a group, even when the project tool applies every fix together.
auto GroupedImportRemovals(std::string_view text, const std::vector<Import>& imports,
                           const std::unordered_set<std::string_view>& named) -> std::vector<Span>
{
    const auto k_Leaf = [&](Span s)
    {
        return s.m_Start < s.m_End && s.m_End <= text.size() && text[s.m_End - 1] != ';' &&
               text.substr(s.m_Start, s.m_End - s.m_Start).find('/') == std::string_view::npos;
    };
    const auto k_Adjacent = [&](Span a, Span b)
    {
        if (a.m_End >= b.m_Start || !k_Leaf(b))
        {
            return false;
        }
        const auto k_Gap = text.substr(a.m_End, b.m_Start - a.m_End);
        return k_Gap.find_first_not_of(", \t\r\n") == std::string_view::npos && std::ranges::count(k_Gap, ',') == 1;
    };
    std::vector<Span> edits;
    for (size_t first = 0; first < imports.size();)
    {
        size_t end = first + 1;
        if (k_Leaf(imports[first].m_Span))
        {
            while (end < imports.size() && k_Adjacent(imports[end - 1].m_Span, imports[end].m_Span))
            {
                ++end;
            }
        }
        if (end > first + 1)
        {
            size_t anchor = first;
            while (anchor < end && !named.contains(imports[anchor].m_Alias))
            {
                ++anchor;
            }
            if (anchor < end)
            {
                edits.resize(end);
                for (size_t i = first; i < anchor; ++i)
                {
                    edits[i] = {imports[i].m_Span.m_Start, imports[i + 1].m_Span.m_Start};
                }
                for (size_t i = anchor + 1; i < end; ++i)
                {
                    edits[i] = {imports[i - 1].m_Span.m_End, imports[i].m_Span.m_End};
                }
            }
        }
        first = end;
    }
    return edits;
}

auto DottedToScoped(std::string_view dotted) -> std::string
{
    std::string out;
    out.reserve(dotted.size() + 8);
    for (const char k_C : dotted)
    {
        if (k_C == '.')
        {
            out += "::";
        }
        else
        {
            out.push_back(k_C);
        }
    }
    return out;
}

} // namespace

void DeadItems(const Unit& unit, UnitRules& rules, const std::unordered_set<const Function*>& conformanceFns)
{
    const auto& index = rules.m_Index;
    const Source& source = *unit.m_Source;
    const auto k_HasExternalUse = [&](std::string_view name, Span itemSpan)
    {
        std::string_view shortName = name;
        if (const size_t k_Dot = name.rfind('.'); k_Dot != std::string_view::npos)
        {
            shortName = name.substr(k_Dot + 1);
        }
        const auto k_It = index.m_CodeWords.find(shortName);
        if (k_It == index.m_CodeWords.end())
        {
            return false;
        }
        for (const auto& refSpan : k_It->second)
        {
            if (refSpan.m_End <= itemSpan.m_Start || refSpan.m_Start >= itemSpan.m_End)
            {
                return true;
            }
        }
        return false;
    };

    static constexpr std::initializer_list<std::string_view> k_DeadWords = {
        "dead",   "unused",     "keep", "kept",  "future", "planned", "reserved", "debug",
        "helper", "diagnostic", "todo", "fixme", "test",   "ffi",     "abi",      "linker",
    };

    const auto k_Check = [&](const auto& item, std::string_view kind, std::string_view keyword)
    {
        if (k_HasExternalUse(item.m_Name, item.m_Span) ||
            HasIntentionalComment(source, index, item.m_Span, "W0927", "dead_code", k_DeadWords, item.m_Doc))
        {
            return;
        }
        Diagnostic d;
        d.m_Message = "unused private " + std::string(kind) + " `" + item.m_Name + "`";
        d.m_Span = FindDeclNameSpan(source, item.m_Span, item.m_Name, keyword);
        rules.Report(std::move(d), DiagnosticRules::k_UnusedPrivateDeclaration, rules.k_UnusedPrivate, item.m_Span);
    };

    for (const auto& f : unit.m_Module.m_Functions)
    {
        if (f.m_PublicSymbol || f.m_PackageOnly || f.m_Name == "main" || f.m_Name.empty() || f.m_Name[0] == '_' ||
            f.m_Name[0] == '$' || f.m_Test || f.m_Bench || f.m_PanicHook || f.m_CAbi != Function::CAbi::None ||
            !f.m_DestructorTarget.empty() || f.m_ConformanceStatement.has_value() || !f.m_AlsoImplements.empty() ||
            f.m_ConformanceQualifier.HasValue() || f.m_HasDefaultBody || f.m_DefaultBodyTemplate || f.m_Closure ||
            f.m_Instance || f.m_Builtin || f.m_AsyncBody != nullptr || f.m_Poisoned || f.m_Placeholder ||
            f.m_PartialBody || conformanceFns.contains(&f) || unit.m_Module.IsStdOnly(f.m_Name) ||
            unit.m_Module.IsPkgOnly(f.m_Name))
        {
            continue;
        }
        k_Check(f, "function", "fn");
    }

    for (const auto& c : unit.m_Module.m_Constants)
    {
        if (c.m_PublicSymbol || c.m_Name.empty() || c.m_Name[0] == '_' || c.m_Name[0] == '$' || c.m_Poisoned ||
            c.m_Placeholder || unit.m_Module.IsStdOnly(c.m_Name) || unit.m_Module.IsPkgOnly(c.m_Name))
        {
            continue;
        }
        k_Check(c, "constant", "const");
    }

    for (const auto& g : unit.m_Module.m_Globals)
    {
        if (g.m_PublicSymbol || g.m_CExtern || g.m_Name.empty() || g.m_Name[0] == '_' || g.m_Name[0] == '$' ||
            g.m_Poisoned || unit.m_Module.IsStdOnly(g.m_Name) || unit.m_Module.IsPkgOnly(g.m_Name))
        {
            continue;
        }
        k_Check(g, "global", g.m_IsStatic ? "static" : "");
    }
}

void UnusedImports(const Program& program, const Unit& unit, UnitRules& rules)
{
    const auto& text = unit.m_Source->m_Text;
    const auto& imports = unit.m_Module.m_Imports;
    // Written imports only: the parser's own (`$io`, `$Range`) and the CLI's test-module
    // imports carry no or borrowed spans.
    const auto k_Written = [&](const Import& import)
    {
        return !import.m_Alias.empty() && import.m_Alias.front() != '$' && !import.m_Alias.starts_with("__agni") &&
               import.m_Span.m_Start < import.m_Span.m_End && import.m_Span.m_End <= text.size();
    };
    size_t header = 0;
    for (const auto& import : imports)
    {
        if (k_Written(import))
        {
            header = std::max(header, import.m_Span.m_End);
        }
    }
    if (header == 0)
    {
        return;
    }
    std::unordered_set<std::string_view> named;
    const std::string_view k_All(text);
    for (size_t i = header; i < k_All.size();)
    {
        if (!WordByte(k_All[i]))
        {
            ++i;
            continue;
        }
        const size_t k_Start = i;
        while (i < k_All.size() && WordByte(k_All[i]))
        {
            ++i;
        }
        const bool k_SingleDot =
            k_Start > 0 && k_All[k_Start - 1] == '.' && !(k_Start > 1 && k_All[k_Start - 2] == '.');
        if (std::isdigit(static_cast<unsigned char>(k_All[k_Start])) || k_SingleDot)
        {
            continue;
        }
        named.insert(k_All.substr(k_Start, i - k_Start));
    }
    std::unordered_set<std::string_view> linkedModules;
    for (const auto& f : unit.m_Module.m_Functions)
    {
        if (!f.m_Instance && !f.m_Poisoned)
        {
            CollectLinkedModulesStmt(f.m_Body.Get(), linkedModules);
        }
    }
    for (const auto& c : unit.m_Module.m_Constants)
    {
        CollectLinkedModulesExpr(c.m_Expr.Get(), linkedModules);
    }
    for (const auto& g : unit.m_Module.m_Globals)
    {
        CollectLinkedModulesExpr(g.m_Initializer.Get(), linkedModules);
    }
    const auto k_Implicit = [&](size_t dependency)
    {
        const auto& depMod = program.m_Units[dependency]->m_Module;
        return linkedModules.contains(depMod.m_Name) ||
               std::ranges::find(unit.m_ImplicitImportUses, &depMod) != unit.m_ImplicitImportUses.end();
    };
    const auto k_Removals = GroupedImportRemovals(k_All, imports, named);
    for (size_t i = 0; i < imports.size(); ++i)
    {
        const auto& import = imports[i];
        if (import.m_PublicSymbol || !k_Written(import) || named.contains(import.m_Alias))
        {
            continue;
        }
        if (const auto k_Module = unit.m_Imports.find(import.m_Alias);
            k_Module != unit.m_Imports.end() &&
            (k_Implicit(k_Module->second) ||
             // The import may be what links the module's C exports into the program.
             std::ranges::any_of(program.m_Units[k_Module->second]->m_Module.m_Functions,
                                 [](const Function& f)
                                 {
                                     return f.m_CAbi == Function::CAbi::Export;
                                 })))
        {
            continue;
        }
        if (const auto k_Symbol = unit.m_ImportedSymbols.find(import.m_Alias);
            k_Symbol != unit.m_ImportedSymbols.end() && k_Implicit(k_Symbol->second.m_Unit))
        {
            continue;
        }
        // A bulk fix can also remove this import. Do not suggest introducing
        // a method if it depends on an import due to disappear.
        if (const auto k_Module = unit.m_Imports.find(import.m_Alias); k_Module != unit.m_Imports.end())
        {
            rules.m_UnusedModules.push_back(program.m_Units[k_Module->second].get());
        }
        std::string spelled;
        for (const char k_C : import.m_Path)
        {
            spelled += k_C == '.' ? std::string("::") : std::string(1, k_C);
        }
        Diagnostic d;
        d.m_Message = "unused import `" + spelled + "`";
        if (import.m_Alias != spelled.substr(spelled.rfind(':') + 1))
        {
            d.m_Message += " (as `" + import.m_Alias + "`)";
        }
        d.m_Span = import.m_Span;
        if (k_All[import.m_Span.m_End - 1] == ';')
        {
            d.m_Fix = std::string{};
        }
        else if (i < k_Removals.size() && k_Removals[i].m_End != 0)
        {
            d.m_FixRange = k_Removals[i];
            d.m_Fix = std::string{};
        }
        // Grouped imports have leaf spans. Permit a directive on the import
        // declaration as well as one immediately above an individual leaf.
        Span declaration;
        if (!rules.m_Exceptions.empty() && k_All[import.m_Span.m_End - 1] != ';')
        {
            const auto& words = rules.m_Index.m_CodeWords;
            if (const auto k_Found = words.find("import"); k_Found != words.end())
            {
                const auto& starts = k_Found->second;
                const auto k_After = std::upper_bound(starts.begin(), starts.end(), import.m_Span.m_Start,
                                                      [](size_t pos, Span s)
                                                      {
                                                          return pos < s.m_Start;
                                                      });
                if (k_After != starts.begin())
                {
                    declaration = *std::prev(k_After);
                }
            }
        }
        rules.Report(std::move(d), DiagnosticRules::k_UnusedImport, rules.k_Imports, import.m_Span, declaration);
    }
}

auto IsStdFacadeUnit(const Unit& unit) -> bool
{
    const auto& m = unit.m_Module;
    if (!m.m_Functions.empty() || !m.m_SynthesizedMethods.empty() || !m.m_Constants.empty() || !m.m_Aliases.empty() ||
        !m.m_Structures.empty() || !m.m_Enumerations.empty() || !m.m_Globals.empty() || !m.m_Interfaces.empty())
    {
        return false;
    }
    return std::ranges::any_of(m.m_Imports,
                               [](const Import& imp)
                               {
                                   return imp.m_PublicSymbol;
                               });
}

void StdFacadeImports(const Unit& unit, const std::unordered_set<std::string_view>& facadeNames,
                      const std::unordered_set<std::string_view>& unitNames, std::vector<Diagnostic>& out)
{
    if (!unit.m_Source)
    {
        return;
    }
    for (const auto& imp : unit.m_Module.m_Imports)
    {
        if (imp.m_Alias.starts_with('$') || imp.m_Span.m_Start >= imp.m_Span.m_End)
        {
            continue;
        }
        const std::string_view k_Path(imp.m_Path);
        std::string_view hitFacade;
        if (facadeNames.contains(k_Path))
        {
            hitFacade = k_Path;
        }
        else if (!unitNames.contains(k_Path))
        {
            if (const size_t k_Dot = k_Path.rfind('.'); k_Dot != std::string_view::npos)
            {
                const std::string_view k_Parent = k_Path.substr(0, k_Dot);
                if (facadeNames.contains(k_Parent))
                {
                    hitFacade = k_Parent;
                }
            }
        }
        if (hitFacade.empty())
        {
            continue;
        }
        Diagnostic d;
        d.m_Code = "W0922";
        d.m_Message =
            "std module must import leaf modules directly instead of facade `" + DottedToScoped(hitFacade) + "`";
        d.m_Span = imp.m_Span;
        d.m_Location = unit.m_Source->Locate(d.m_Span);
        out.push_back(std::move(d));
    }
}

} // namespace Agni
