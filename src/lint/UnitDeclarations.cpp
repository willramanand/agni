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
    std::string_view link = e->link_name.Str();
    for (const std::string_view prefix : {"crux_fn_", "crux_const_", "crux_static_"}) {
        if (link.starts_with(prefix)) {
            link.remove_prefix(prefix.size());
            if (const size_t dollar = link.find('$'); dollar != std::string_view::npos) {
                out.insert(link.substr(0, dollar));
            }
            break;
        }
    }
    collect_linked_modules_expr(e->count.get(), out);
    for (const auto& a : e->args) {
        collect_linked_modules_expr(a.get(), out);
    }
    for (const auto& arm : e->arms) {
        if (arm) {
            collect_linked_modules_expr(arm->guard.get(), out);
            collect_linked_modules_expr(arm->expr.get(), out);
            collect_linked_modules_stmt(arm->body.get(), out);
        }
    }
}

void collect_linked_modules_stmt(const Stmt* st, std::unordered_set<std::string_view>& out) {
    if (!st) {
        return;
    }
    collect_linked_modules_expr(st->expr.get(), out);
    collect_linked_modules_expr(st->condition.get(), out);
    collect_linked_modules_expr(st->place.get(), out);
    collect_linked_modules_stmt(st->init.get(), out);
    collect_linked_modules_stmt(st->increment.get(), out);
    collect_linked_modules_stmt(st->body.get(), out);
    collect_linked_modules_stmt(st->otherwise.get(), out);
    for (const auto& s : st->statements) {
        collect_linked_modules_stmt(s.get(), out);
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
        if (leaf(imports[first].span)) {
            while (end < imports.size() && adjacent(imports[end - 1].span, imports[end].span)) {
                ++end;
            }
        }
        if (end > first + 1) {
            size_t anchor = first;
            while (anchor < end && !named.contains(imports[anchor].alias)) {
                ++anchor;
            }
            if (anchor < end) {
                edits.resize(end);
                for (size_t i = first; i < anchor; ++i) {
                    edits[i] = {imports[i].span.m_Start, imports[i + 1].span.m_Start};
                }
                for (size_t i = anchor + 1; i < end; ++i) {
                    edits[i] = {imports[i - 1].span.m_End, imports[i].span.m_End};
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
    const Source& source = *unit.source;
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
        if (has_external_use(item.name, item.span) ||
            has_intentional_comment(source, index, item.span, "W0927", "dead_code", kDeadWords,
                                    item.doc)) {
            return;
        }
        Diagnostic d;
        d.m_Message = "unused private " + std::string(kind) + " `" + item.name + "`";
        d.m_Span = find_decl_name_span(source, item.span, item.name, keyword);
        rules.report(std::move(d), diagnostic_rules::unused_private_declaration,
                     rules.unused_private, item.span);
    };

    for (const auto& f : unit.module.functions) {
        if (f.public_symbol || f.package_only || f.name == "main" || f.name.empty() ||
            f.name[0] == '_' || f.name[0] == '$' || f.test || f.bench || f.panic_hook ||
            f.c_abi != Function::CAbi::None || !f.destructor_target.empty() ||
            f.conformance_statement.has_value() || !f.also_implements.empty() ||
            f.conformance_qualifier.has_value() || f.has_default_body || f.default_body_template ||
            f.closure || f.instance || f.builtin || f.async_body != nullptr || f.poisoned ||
            f.placeholder || f.partial_body || conformance_fns.contains(&f) ||
            unit.module.is_std_only(f.name) || unit.module.is_pkg_only(f.name)) {
            continue;
        }
        check(f, "function", "fn");
    }

    for (const auto& c : unit.module.constants) {
        if (c.public_symbol || c.name.empty() || c.name[0] == '_' || c.name[0] == '$' ||
            c.poisoned || c.placeholder || unit.module.is_std_only(c.name) ||
            unit.module.is_pkg_only(c.name)) {
            continue;
        }
        check(c, "constant", "const");
    }

    for (const auto& g : unit.module.globals) {
        if (g.public_symbol || g.c_extern || g.name.empty() || g.name[0] == '_' ||
            g.name[0] == '$' || g.poisoned || unit.module.is_std_only(g.name) ||
            unit.module.is_pkg_only(g.name)) {
            continue;
        }
        check(g, "global", g.is_static ? "static" : "");
    }
}

void unused_imports(const Program& program, const Unit& unit, UnitRules& rules) {
    const auto& text = unit.source->m_Text;
    const auto& imports = unit.module.imports;
    // Written imports only: the parser's own (`$io`, `$Range`) and the CLI's test-module
    // imports carry no or borrowed spans.
    const auto written = [&](const Import& import) {
        return !import.alias.empty() && import.alias.front() != '$' &&
               !import.alias.starts_with("__crux") && import.span.m_Start < import.span.m_End &&
               import.span.m_End <= text.size();
    };
    size_t header = 0;
    for (const auto& import : imports) {
        if (written(import)) {
            header = std::max(header, import.span.m_End);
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
    for (const auto& f : unit.module.functions) {
        if (!f.instance && !f.poisoned) {
            collect_linked_modules_stmt(f.body.get(), linked_modules);
        }
    }
    for (const auto& c : unit.module.constants) {
        collect_linked_modules_expr(c.expr.get(), linked_modules);
    }
    for (const auto& g : unit.module.globals) {
        collect_linked_modules_expr(g.initializer.get(), linked_modules);
    }
    const auto implicit = [&](size_t dependency) {
        const auto& dep_mod = program.units[dependency]->module;
        return linked_modules.contains(dep_mod.name) ||
               std::ranges::find(unit.implicit_import_uses, &dep_mod) !=
                   unit.implicit_import_uses.end();
    };
    const auto removals = grouped_import_removals(all, imports, named);
    for (size_t i = 0; i < imports.size(); ++i) {
        const auto& import = imports[i];
        if (import.public_symbol || !written(import) || named.contains(import.alias)) {
            continue;
        }
        if (const auto module = unit.imports.find(import.alias);
            module != unit.imports.end() &&
            (implicit(module->second) ||
             // The import may be what links the module's C exports into the program.
             std::ranges::any_of(
                 program.units[module->second]->module.functions,
                 [](const Function& f) { return f.c_abi == Function::CAbi::Export; }))) {
            continue;
        }
        if (const auto symbol = unit.imported_symbols.find(import.alias);
            symbol != unit.imported_symbols.end() && implicit(symbol->second.unit)) {
            continue;
        }
        // A bulk fix can also remove this import. Do not suggest introducing
        // a method if it depends on an import due to disappear.
        if (const auto module = unit.imports.find(import.alias); module != unit.imports.end()) {
            rules.unused_modules.push_back(program.units[module->second].get());
        }
        std::string spelled;
        for (const char c : import.path) {
            spelled += c == '.' ? std::string("::") : std::string(1, c);
        }
        Diagnostic d;
        d.m_Message = "unused import `" + spelled + "`";
        if (import.alias != spelled.substr(spelled.rfind(':') + 1)) {
            d.m_Message += " (as `" + import.alias + "`)";
        }
        d.m_Span = import.span;
        if (all[import.span.m_End - 1] == ';') {
            d.m_Fix = std::string{};
        } else if (i < removals.size() && removals[i].m_End != 0) {
            d.m_FixRange = removals[i];
            d.m_Fix = std::string{};
        }
        // Grouped imports have leaf spans. Permit a directive on the import
        // declaration as well as one immediately above an individual leaf.
        Span declaration;
        if (!rules.exceptions.empty() && all[import.span.m_End - 1] != ';') {
            const auto& words = rules.index.code_words;
            if (auto found = words.find("import"); found != words.end()) {
                const auto& starts = found->second;
                const auto after =
                    std::upper_bound(starts.begin(), starts.end(), import.span.m_Start,
                                     [](size_t pos, Span s) { return pos < s.m_Start; });
                if (after != starts.begin()) {
                    declaration = *std::prev(after);
                }
            }
        }
        rules.report(std::move(d), diagnostic_rules::unused_import, rules.imports, import.span,
                     declaration);
    }
}

bool is_std_facade_unit(const Unit& unit) {
    const auto& m = unit.module;
    if (!m.functions.empty() || !m.synthesized_methods.empty() || !m.constants.empty() ||
        !m.aliases.empty() || !m.structures.empty() || !m.enumerations.empty() ||
        !m.globals.empty() || !m.interfaces.empty()) {
        return false;
    }
    return std::ranges::any_of(m.imports, [](const Import& imp) { return imp.public_symbol; });
}

void std_facade_imports(const Unit& unit, const std::unordered_set<std::string_view>& facade_names,
                        const std::unordered_set<std::string_view>& unit_names,
                        std::vector<Diagnostic>& out) {
    if (!unit.source) {
        return;
    }
    for (const auto& imp : unit.module.imports) {
        if (imp.alias.starts_with('$') || imp.span.m_Start >= imp.span.m_End) {
            continue;
        }
        const std::string_view path(imp.path);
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
        d.m_Span = imp.span;
        d.m_Location = unit.source->Locate(d.m_Span);
        out.push_back(std::move(d));
    }
}

} // namespace Agni
