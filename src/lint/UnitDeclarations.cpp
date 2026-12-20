#include "lint/UnitDeclarations.hpp"

#include "diagnostic_rules.hpp"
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

namespace Agni {
namespace {

// D1105: W0922, an explicit `import` whose binding the module never names. Conservative (no
// false positives): a binding counts as used when its name appears as a word anywhere after
// the import header (bodies, types, comments and doc links, string and interpolation text,
// and every inactive `@target` block, which the check never saw), except right after a `.`
// (a member), or when a method resolved through the imported module (an impl or conformance
// statement there, `Unit::implicit_import_uses`). `pub import` re-exports are never flagged.
// The scan runs only when linting, so builds pay nothing.
void collect_linked_modules_stmt(const Stmt* st, std::unordered_set<std::string_view>& out);

void collect_linked_modules_expr(const Expr* e, std::unordered_set<std::string_view>& out) {
    if (!e) {
        return;
    }
    std::string_view link = e->m_LinkName.Str();
    for (const std::string_view prefix : {"crux_fn_", "crux_const_", "crux_static_"}) {
        if (link.starts_with(prefix)) {
            link.remove_prefix(prefix.size());
            if (const size_t dollar = link.find('$'); dollar != std::string_view::npos) {
                out.insert(link.substr(0, dollar));
            }
            break;
        }
    }
    collect_linked_modules_expr(e->m_Count.get(), out);
    for (const auto& a : e->m_Args) {
        collect_linked_modules_expr(a.Get(), out);
    }
    for (const auto& arm : e->m_Arms) {
        if (arm) {
            collect_linked_modules_expr(arm->m_Guard.Get(), out);
            collect_linked_modules_expr(arm->m_Expr.Get(), out);
            collect_linked_modules_stmt(arm->m_Body.Get(), out);
        }
    }
}

void collect_linked_modules_stmt(const Stmt* st, std::unordered_set<std::string_view>& out) {
    if (!st) {
        return;
    }
    collect_linked_modules_expr(st->m_Expr.Get(), out);
    collect_linked_modules_expr(st->m_Condition.Get(), out);
    collect_linked_modules_expr(st->m_Place.Get(), out);
    collect_linked_modules_stmt(st->m_Init.Get(), out);
    collect_linked_modules_stmt(st->m_Increment.Get(), out);
    collect_linked_modules_stmt(st->m_Body.Get(), out);
    collect_linked_modules_stmt(st->m_Otherwise.Get(), out);
    for (const auto& s : st->m_Statements) {
        collect_linked_modules_stmt(s.Get(), out);
    }
}

// Adjacent parsed leaves belong to the same group only across plain whitespace
// and one comma. A nested group, an attribute or a comment breaks the run.
// Anchor removals on a named leaf so independent fixes never share a comma
// or empty a group, even when the project tool applies every fix together.
std::vector<Span> grouped_import_removals(std::string_view text, const std::vector<Import>& imports,
                                          const std::unordered_set<std::string_view>& named) {
    const auto leaf = [&](Span s) {
        return s.m_Start < s.m_End && s.m_End <= text.size() && text[s.m_End - 1] != ';' &&
               text.substr(s.m_Start, s.m_End - s.m_Start).find('/') == std::string_view::npos;
    };
    const auto adjacent = [&](Span a, Span b) {
        if (a.m_End >= b.m_Start || !leaf(b)) {
            return false;
        }
        const auto gap = text.substr(a.m_End, b.m_Start - a.m_End);
        return gap.find_first_not_of(", \t\r\n") == std::string_view::npos &&
               std::ranges::count(gap, ',') == 1;
    };
    std::vector<Span> edits;
    for (size_t first = 0; first < imports.size();) {
        size_t end = first + 1;
        if (leaf(imports[first].m_Span)) {
            while (end < imports.size() && adjacent(imports[end - 1].m_Span, imports[end].m_Span)) {
                ++end;
            }
        }
        if (end > first + 1) {
            size_t anchor = first;
            while (anchor < end && !named.contains(imports[anchor].m_Alias)) {
                ++anchor;
            }
            if (anchor < end) {
                edits.resize(end);
                for (size_t i = first; i < anchor; ++i) {
                    edits[i] = {imports[i].m_Span.m_Start, imports[i + 1].m_Span.m_Start};
                }
                for (size_t i = anchor + 1; i < end; ++i) {
                    edits[i] = {imports[i - 1].m_Span.m_End, imports[i].m_Span.m_End};
                }
            }
        }
        first = end;
    }
    return edits;
}

std::string dotted_to_scoped(std::string_view dotted) {
    std::string out;
    out.reserve(dotted.size() + 8);
    for (const char c : dotted) {
        if (c == '.') {
            out += "::";
        } else {
            out.push_back(c);
        }
    }
    return out;
}

} // namespace

void dead_items(const Unit& unit, UnitRules& rules,
                const std::unordered_set<const Function*>& conformance_fns) {
    const auto& index = rules.index;
    const Source& source = *unit.m_Source;
    const auto has_external_use = [&](std::string_view name, Span item_span) {
        std::string_view short_name = name;
        if (const size_t dot = name.rfind('.'); dot != std::string_view::npos) {
            short_name = name.substr(dot + 1);
        }
        const auto it = index.code_words.find(short_name);
        if (it == index.code_words.end()) {
            return false;
        }
        for (const auto& ref_span : it->second) {
            if (ref_span.m_End <= item_span.m_Start || ref_span.m_Start >= item_span.m_End) {
                return true;
            }
        }
        return false;
    };

    static constexpr std::initializer_list<std::string_view> kDeadWords = {
        "dead",   "unused",     "keep", "kept",  "future", "planned", "reserved", "debug",
        "helper", "diagnostic", "todo", "fixme", "test",   "ffi",     "abi",      "linker",
    };

    const auto check = [&](const auto& item, std::string_view kind, std::string_view keyword) {
        if (has_external_use(item.m_Name, item.m_Span) ||
            has_intentional_comment(source, index, item.m_Span, "W0927", "dead_code", kDeadWords,
                                    item.m_Doc)) {
            return;
        }
        Diagnostic d;
        d.m_Message = "unused private " + std::string(kind) + " `" + item.m_Name + "`";
        d.m_Span = find_decl_name_span(source, item.m_Span, item.m_Name, keyword);
        rules.report(std::move(d), diagnostic_rules::unused_private_declaration,
                     rules.unused_private, item.m_Span);
    };

    for (const auto& f : unit.m_Module.m_Functions) {
        if (f.m_PublicSymbol || f.m_PackageOnly || f.m_Name == "main" || f.m_Name.empty() ||
            f.m_Name[0] == '_' || f.m_Name[0] == '$' || f.m_Test || f.m_Bench || f.m_PanicHook ||
            f.m_CAbi != Function::CAbi::None || !f.m_DestructorTarget.empty() ||
            f.m_ConformanceStatement.has_value() || !f.m_AlsoImplements.empty() ||
            f.m_ConformanceQualifier.HasValue() || f.m_HasDefaultBody || f.m_DefaultBodyTemplate ||
            f.m_Closure || f.m_Instance || f.m_Builtin || f.m_AsyncBody != nullptr || f.m_Poisoned ||
            f.m_Placeholder || f.m_PartialBody || conformance_fns.contains(&f) ||
            unit.m_Module.IsStdOnly(f.m_Name) || unit.m_Module.IsPkgOnly(f.m_Name)) {
            continue;
        }
        check(f, "function", "fn");
    }

    for (const auto& c : unit.m_Module.m_Constants) {
        if (c.m_PublicSymbol || c.m_Name.empty() || c.m_Name[0] == '_' || c.m_Name[0] == '$' ||
            c.m_Poisoned || c.m_Placeholder || unit.m_Module.IsStdOnly(c.m_Name) ||
            unit.m_Module.IsPkgOnly(c.m_Name)) {
            continue;
        }
        check(c, "constant", "const");
    }

    for (const auto& g : unit.m_Module.m_Globals) {
        if (g.m_PublicSymbol || g.m_CExtern || g.m_Name.empty() || g.m_Name[0] == '_' ||
            g.m_Name[0] == '$' || g.m_Poisoned || unit.m_Module.IsStdOnly(g.m_Name) ||
            unit.m_Module.IsPkgOnly(g.m_Name)) {
            continue;
        }
        check(g, "global", g.m_IsStatic ? "static" : "");
    }
}

void unused_imports(const Program& program, const Unit& unit, UnitRules& rules) {
    const auto& text = unit.m_Source->m_Text;
    const auto& imports = unit.m_Module.m_Imports;
    // Written imports only: the parser's own (`$io`, `$Range`) and the CLI's test-module
    // imports carry no or borrowed spans.
    const auto written = [&](const Import& import) {
        return !import.m_Alias.empty() && import.m_Alias.front() != '$' &&
               !import.m_Alias.starts_with("__crux") && import.m_Span.m_Start < import.m_Span.m_End &&
               import.m_Span.m_End <= text.size();
    };
    size_t header = 0;
    for (const auto& import : imports) {
        if (written(import)) {
            header = std::max(header, import.m_Span.m_End);
        }
    }
    if (header == 0) {
        return;
    }
    std::unordered_set<std::string_view> named;
    const std::string_view all(text);
    for (size_t i = header; i < all.size();) {
        if (!word_byte(all[i])) {
            ++i;
            continue;
        }
        const size_t start = i;
        while (i < all.size() && word_byte(all[i])) {
            ++i;
        }
        if (std::isdigit(static_cast<unsigned char>(all[start])) || all[start - 1] == '.') {
            continue;
        }
        named.insert(all.substr(start, i - start));
    }
    std::unordered_set<std::string_view> linked_modules;
    for (const auto& f : unit.m_Module.m_Functions) {
        if (!f.m_Instance && !f.m_Poisoned) {
            collect_linked_modules_stmt(f.m_Body.Get(), linked_modules);
        }
    }
    for (const auto& c : unit.m_Module.m_Constants) {
        collect_linked_modules_expr(c.m_Expr.Get(), linked_modules);
    }
    for (const auto& g : unit.m_Module.m_Globals) {
        collect_linked_modules_expr(g.m_Initializer.Get(), linked_modules);
    }
    const auto implicit = [&](size_t dependency) {
        const auto& dep_mod = program.m_Units[dependency]->m_Module;
        return linked_modules.contains(dep_mod.m_Name) ||
               std::ranges::find(unit.m_ImplicitImportUses, &dep_mod) !=
                   unit.m_ImplicitImportUses.end();
    };
    const auto removals = grouped_import_removals(all, imports, named);
    for (size_t i = 0; i < imports.size(); ++i) {
        const auto& import = imports[i];
        if (import.m_PublicSymbol || !written(import) || named.contains(import.m_Alias)) {
            continue;
        }
        if (const auto module = unit.m_Imports.find(import.m_Alias);
            module != unit.m_Imports.end() &&
            (implicit(module->second) ||
             // The import may be what links the module's C exports into the program.
             std::ranges::any_of(
                 program.m_Units[module->second]->m_Module.m_Functions,
                 [](const Function& f) { return f.m_CAbi == Function::CAbi::Export; }))) {
            continue;
        }
        if (const auto symbol = unit.m_ImportedSymbols.find(import.m_Alias);
            symbol != unit.m_ImportedSymbols.end() && implicit(symbol->second.m_Unit)) {
            continue;
        }
        // A bulk fix can also remove this import. Do not suggest introducing
        // a method if it depends on an import due to disappear.
        if (const auto module = unit.m_Imports.find(import.m_Alias); module != unit.m_Imports.end()) {
            rules.unused_modules.push_back(program.m_Units[module->second].get());
        }
        std::string spelled;
        for (const char c : import.m_Path) {
            spelled += c == '.' ? std::string("::") : std::string(1, c);
        }
        Diagnostic d;
        d.m_Message = "unused import `" + spelled + "`";
        if (import.m_Alias != spelled.substr(spelled.rfind(':') + 1)) {
            d.m_Message += " (as `" + import.m_Alias + "`)";
        }
        d.m_Span = import.m_Span;
        if (all[import.m_Span.m_End - 1] == ';') {
            d.m_Fix = std::string{};
        } else if (i < removals.size() && removals[i].m_End != 0) {
            d.m_FixRange = removals[i];
            d.m_Fix = std::string{};
        }
        // Grouped imports have leaf spans. Permit a directive on the import
        // declaration as well as one immediately above an individual leaf.
        Span declaration;
        if (!rules.exceptions.empty() && all[import.m_Span.m_End - 1] != ';') {
            const auto& words = rules.index.code_words;
            if (auto found = words.find("import"); found != words.end()) {
                const auto& starts = found->second;
                const auto after =
                    std::upper_bound(starts.begin(), starts.end(), import.m_Span.m_Start,
                                     [](size_t pos, Span s) { return pos < s.m_Start; });
                if (after != starts.begin()) {
                    declaration = *std::prev(after);
                }
            }
        }
        rules.report(std::move(d), diagnostic_rules::unused_import, rules.imports, import.m_Span,
                     declaration);
    }
}

bool is_std_facade_unit(const Unit& unit) {
    const auto& m = unit.m_Module;
    if (!m.m_Functions.empty() || !m.m_SynthesizedMethods.empty() || !m.m_Constants.empty() ||
        !m.m_Aliases.empty() || !m.m_Structures.empty() || !m.m_Enumerations.empty() ||
        !m.m_Globals.empty() || !m.m_Interfaces.empty()) {
        return false;
    }
    return std::ranges::any_of(m.m_Imports, [](const Import& imp) { return imp.m_PublicSymbol; });
}

void std_facade_imports(const Unit& unit, const std::unordered_set<std::string_view>& facade_names,
                        const std::unordered_set<std::string_view>& unit_names,
                        std::vector<Diagnostic>& out) {
    if (!unit.m_Source) {
        return;
    }
    for (const auto& imp : unit.m_Module.m_Imports) {
        if (imp.m_Alias.starts_with('$') || imp.m_Span.m_Start >= imp.m_Span.m_End) {
            continue;
        }
        const std::string_view path(imp.m_Path);
        std::string_view hit_facade;
        if (facade_names.contains(path)) {
            hit_facade = path;
        } else if (!unit_names.contains(path)) {
            if (const size_t dot = path.rfind('.'); dot != std::string_view::npos) {
                const std::string_view parent = path.substr(0, dot);
                if (facade_names.contains(parent)) {
                    hit_facade = parent;
                }
            }
        }
        if (hit_facade.empty()) {
            continue;
        }
        Diagnostic d;
        d.m_Code = "W0922";
        d.m_Message = "std module must import leaf modules directly instead of facade `" +
                    dotted_to_scoped(hit_facade) + "`";
        d.m_Span = imp.m_Span;
        d.m_Location = unit.m_Source->Locate(d.m_Span);
        out.push_back(std::move(d));
    }
}

} // namespace Agni
