#include "doc/check.hpp"

#include "doc/doc_comment.hpp"
#include "doc/model.hpp"
#include "syntax/lexer.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace crux::doc {
namespace {

constexpr std::array<std::string_view, 8> known_tags{"param",   "returns", "fails", "panics",
                                                     "example", "see",     "since", "deprecated"};

bool is_version(const std::string& text) {
    // Dotted decimal: `0.4`, `1.2.3`.
    if (text.empty() || text.front() == '.' || text.back() == '.') {
        return false;
    }
    for (size_t i = 0; i < text.size(); ++i) {
        char c = text[i];
        if (c == '.' ? text[i + 1] == '.' : (c < '0' || c > '9')) {
            return false;
        }
    }
    return true;
}

// An `@example` runs only through its first ```agni fence (doc_examples): a line starting with
// three backticks whose info string is `agni` or `agni attrs`.
bool has_crux_fence(std::string_view text) {
    for (size_t pos = 0; pos <= text.size();) {
        const size_t end = std::min(text.find('\n', pos), text.size());
        const auto line = text.substr(pos, end - pos);
        pos = end + 1;
        if (agni_info(fence_info(line))) {
            return true;
        }
    }
    return false;
}

struct Checker {
    Program& program;
    const Source& source;
    std::vector<Diagnostic>& out;

    void report(std::string code, std::string message, Span span) {
        Diagnostic diagnostic{std::move(code), std::move(message), span, source.locate(span)};
        out.push_back(std::move(diagnostic));
    }

    void missing(bool is_public, Span doc, Span at, const std::string& kind,
                 const std::string& name) {
        if (is_public && doc.end == 0) {
            report("W0700", "missing docs on pub " + kind + " '" + name + "'", at);
        }
    }

    // Tags every item may carry; returns false for a tag only functions take (handled by the
    // caller), true when handled here.
    bool common_tag(const DocTag& tag) {
        if (std::ranges::find(known_tags, tag.name) == known_tags.end()) {
            report("W0707", "unknown doc tag '@" + tag.name + "'", tag.span);
            return true;
        }
        if (tag.name == "since") {
            auto version = tag.text.substr(0, tag.text.find_first_of(" \t\n"));
            if (!is_version(version)) {
                report("W0709", "@since takes a dotted version (like 0.4)", tag.span);
            }
            return true;
        }
        if (tag.name == "example" && !has_crux_fence(tag.text)) {
            report("W0711", "@example has no ```agni fence (it is not run)", tag.span);
        }
        return tag.name != "param" && tag.name != "returns" && tag.name != "fails";
    }

    // Non-function items: `@param` / `@returns` / `@fails` name nothing there.
    void item(Span doc) {
        if (doc.end == 0) {
            return;
        }
        for (const auto& tag : parse_doc_comment(source.text, doc).tags) {
            if (common_tag(tag)) {
                continue;
            }
            if (tag.name == "param") {
                report("E0702", "@param '" + tag.argument + "' on an item without parameters",
                       tag.span);
            } else if (tag.name == "returns") {
                report("W0703", "@returns on an item that returns nothing", tag.span);
            } else {
                report("E0704", "@fails on an item without 'fails'", tag.span);
            }
        }
    }

    const Enumeration* error_enum(const Type& error, const std::string& module_name) const {
        // Keys are `module.Name` (checker.cpp enumeration table): qualified first, so a local
        // enum wins over a same-named one elsewhere; bare = an already-qualified type name.
        for (const auto& name : {module_name + "." + error.name.str(), error.name.str()}) {
            if (auto found = program.enumerations->find(name);
                found != program.enumerations->end()) {
                return found->second;
            }
        }
        return nullptr;
    }

    // A group is shorthand for one tag per listed case. Account for every member
    // individually so adding a variant still produces a missing-case diagnostic.
    void failure_cases(const DocTag& tag, const Enumeration& errors,
                       std::set<std::string, std::less<>>& covered) {
        if (tag.argument.find(',') != std::string::npos &&
            tag.text.find_first_not_of(" \t\r\n") == std::string::npos) {
            report("E0704", "grouped @fails cases require a shared explanation", tag.span);
        }
        size_t start = 0;
        while (true) {
            const auto comma = tag.argument.find(',', start);
            const auto name = tag.argument.substr(start, comma - start);
            const bool known = std::any_of(errors.variants.begin(), errors.variants.end(),
                                           [&](const Variant& v) { return v.name == name; });
            if (!known) {
                report("E0704", "@fails '" + name + "' is not a case of '" + errors.name + "'",
                       tag.span);
            } else if (!covered.insert(name).second) {
                report("E0704", "@fails '" + name + "' repeated", tag.span);
            }
            if (comma == std::string::npos) {
                break;
            }
            start = comma + 1;
        }
    }

    void function(const Function& function, const std::string& module_name) {
        if (function.doc.end == 0) {
            return;
        }
        auto comment = parse_doc_comment(source.text, function.doc);
        const bool fallible = function.result.form == Type::Result;
        const Type& value =
            fallible && function.result.element ? *function.result.element : function.result;
        const bool unit = value.form == Type::Named && value.name == "void";
        const Enumeration* errors = fallible && function.result.error
                                        ? error_enum(*function.result.error, module_name)
                                        : nullptr;
        std::set<std::string, std::less<>> params, variants;
        size_t unnamed_fails = 0;
        for (const auto& tag : comment.tags) {
            if (common_tag(tag)) {
                continue;
            }
            if (tag.name == "param") {
                bool known =
                    tag.argument != "self" &&
                    std::any_of(function.parameters.begin(), function.parameters.end(),
                                [&](const Parameter& p) { return p.name == tag.argument; });
                if (!known) {
                    report("E0702", "@param '" + tag.argument + "' names no parameter", tag.span);
                } else if (!params.insert(tag.argument).second) {
                    report("E0702", "@param '" + tag.argument + "' repeated", tag.span);
                }
            } else if (tag.name == "returns") {
                if (unit) {
                    report("W0703", "@returns on a function that returns nothing", tag.span);
                }
            } else if (!fallible) {
                report("E0704", "@fails on a function without 'fails'", tag.span);
            } else if (errors) {
                failure_cases(tag, *errors, variants);
            } else if (++unnamed_fails > 1) {
                // Non-enum error type: one unnamed `@fails text` (D313, D316).
                report("E0704", "@fails repeated (the error type is not an enum: one @fails)",
                       tag.span);
            }
        }
        Span at{function.doc.start, function.doc.start + 3};
        if (errors) {
            for (const auto& variant : errors->variants) {
                if (!variants.contains(variant.name)) {
                    report("W0706", "'fails' case '" + variant.name + "' has no @fails", at);
                }
            }
        } else if (fallible && unnamed_fails == 0) {
            report("W0706", "'fails' has no @fails", at);
        }
    }

    void unit(Unit& unit) {
        const auto& module = unit.module;
        for (const auto& function : module.functions) {
            if (function.test) {
                continue; // L3: tests are not API
            }
            if (function.destructor_target.empty()) {
                missing(function.public_symbol, function.doc, function.span, "fn", function.name);
            }
            this->function(function, module.name);
        }
        for (const auto& constant : module.constants) {
            missing(constant.public_symbol, constant.doc, constant.span, "const", constant.name);
            item(constant.doc);
        }
        for (const auto& alias : module.aliases) {
            missing(alias.public_symbol, alias.doc, alias.span, "type", alias.name);
            item(alias.doc);
        }
        for (const auto& global : module.globals) {
            missing(global.public_symbol, global.doc, global.span, "global", global.name);
            item(global.doc);
        }
        for (const auto& structure : module.structures) {
            missing(structure.public_symbol, structure.doc, structure.span, "struct",
                    structure.name);
            item(structure.doc);
            for (const auto& field : structure.fields) {
                missing(structure.public_symbol && field.public_symbol, field.doc, field.span,
                        "field", structure.name + "." + field.name);
                item(field.doc);
            }
        }
        for (const auto& enumeration : module.enumerations) {
            missing(enumeration.public_symbol, enumeration.doc, enumeration.span, "enum",
                    enumeration.name);
            item(enumeration.doc);
            for (const auto& variant : enumeration.variants) {
                item(variant.doc); // variants: no W0700 (D317)
                for (const auto& field : variant.fields) {
                    item(field.doc);
                }
            }
        }
        for (const auto& interface : module.interfaces) {
            item(interface.doc); // no W0700 yet: std has undocumented pub interfaces
            for (const auto& requirement : interface.requirements) {
                function(requirement, module.name);
            }
            for (const auto& type : interface.types) {
                item(type.doc);
            }
        }
    }
};

bool inactive(const Unit& unit, Span block) {
    const std::string& text = unit.source->text;
    return std::any_of(unit.inactive_spans.begin(), unit.inactive_spans.end(), [&](Span span) {
        bool inside = block.start >= span.start && block.end <= span.end;
        if (inside || block.end > span.start || span.start > text.size()) {
            return inside;
        }
        // Directly above: only blanks and at most one newline before the (maybe indented) item.
        auto gap = std::string_view(text).substr(block.end, span.start - block.end);
        return gap.find_first_not_of(" \t\r\n") == std::string_view::npos &&
               std::count(gap.begin(), gap.end(), '\n') <= 1;
    });
}

// E0705 (D308: all code): every `{@link}` / `@see` of the unit's blocks resolves in its module.
void links(const Program& program, size_t index, std::vector<Diagnostic>& out) {
    const Unit& unit = *program.units[index];
    const Module& module = unit.module;
    std::vector<Span> docs{module.doc};
    auto add = [&](const auto& items) {
        for (const auto& item : items) {
            docs.push_back(item.doc);
        }
    };
    add(module.functions);
    add(module.constants);
    add(module.aliases);
    add(module.globals);
    add(module.structures);
    add(module.enumerations);
    for (const auto& structure : module.structures) {
        add(structure.fields);
    }
    for (const auto& enumeration : module.enumerations) {
        add(enumeration.variants);
        for (const auto& variant : enumeration.variants) {
            add(variant.fields);
        }
    }
    for (Span doc : docs) {
        if (doc.end == 0) {
            continue;
        }
        for (const auto& link : doc_links(unit.source->text, doc)) {
            if (!resolve_link(program, index, link.path)) {
                out.push_back({"E0705",
                               link.path.empty()
                                   ? std::string("empty doc link")
                                   : "doc link '" + link.path + "' names nothing in module scope",
                               link.span, unit.source->locate(link.span)});
            }
        }
    }
}

// A unit of the std tree (history.md#crux-doc "Tags": missing docs, unknown tags, raw HTML are
// errors there). D332: keyed on where the source lives (inside `root`, the real std tree), never on
// the module name, so a package naming its own module `std::x` keeps plain warnings.
bool is_std(const std::filesystem::path& root, const std::string& source_path) {
    if (root.empty()) {
        return false;
    }
    std::error_code error;
    const auto base = std::filesystem::weakly_canonical(root, error);
    if (error) {
        return false;
    }
    const auto file = std::filesystem::weakly_canonical(source_path, error);
    if (error) {
        return false;
    }
    const auto relative = file.lexically_relative(base);
    return !relative.empty() && *relative.begin() != "..";
}

// D331: a promoted check keeps its number and takes the `E` letter (`W0700` -> `E0700`), so the
// error channel, exit code and `checks.docs` follow the existing code-letter rule.
void promote_std(std::vector<Diagnostic>& out, size_t first) {
    for (size_t i = first; i < out.size(); ++i) {
        // The raw HTML / image check joins once it is reported (history.md#hardening-debt).
        auto& code = out[i].code;
        if (code == "W0700" || code == "W0707") {
            code = code == "W0700" ? "E0700" : "E0707";
            out[i].message += " (an error in std)";
        }
    }
}

} // namespace

std::vector<Diagnostic> check_docs(Program& program, const std::filesystem::path& std_root,
                                   const Source* only) {
    std::vector<Diagnostic> out;
    if (program.units.empty()) {
        return out;
    }
    const auto& package = program.units[0]->package_id;
    for (auto& unit : program.units) {
        if (unit->package_id != package || (only && unit->source != only)) {
            continue;
        }
        const size_t first = out.size();
        std::vector<Trivia> trivia;
        auto tokens = lex(*unit->source, &trivia);
        for (auto& orphan : attach_doc_comments(*unit->source, tokens, trivia, unit->module)) {
            // A block above an item `@target` dropped is not an orphan.
            if (!inactive(*unit, orphan.span)) {
                out.push_back(std::move(orphan));
            }
        }
        Checker{program, *unit->source, out}.unit(*unit);
        links(program, static_cast<size_t>(&unit - program.units.data()), out);
        // Source order within the unit (orphans, item checks and links are found in separate
        // passes).
        std::stable_sort(
            out.begin() + static_cast<std::ptrdiff_t>(first), out.end(),
            [](const Diagnostic& a, const Diagnostic& b) { return a.span.start < b.span.start; });
        if (is_std(std_root, unit->source->path)) {
            promote_std(out, first);
        }
    }
    return out;
}

namespace {

bool is_allocator_bound_name(std::string_view text) {
    size_t pos = 0;
    while (pos <= text.size()) {
        size_t next = text.find('+', pos);
        if (next == std::string_view::npos) {
            next = text.size();
        }
        auto part = text.substr(pos, next - pos);
        while (!part.empty() && std::isspace(static_cast<unsigned char>(part.front()))) {
            part.remove_prefix(1);
        }
        while (!part.empty() && std::isspace(static_cast<unsigned char>(part.back()))) {
            part.remove_suffix(1);
        }
        if (part == "Allocator" || part == "std::memory::Allocator" ||
            part == "std.memory.Allocator" || part.ends_with("::Allocator") ||
            part.ends_with(".Allocator")) {
            return true;
        }
        pos = next + 1;
    }
    return false;
}

bool generic_param_is_allocator(const GenericParam& gp) {
    for (const auto& iface : gp.interfaces) {
        if (iface.second &&
            (iface.second->name == "Allocator" || iface.second->name.ends_with(".Allocator") ||
             iface.second->name.ends_with("::Allocator"))) {
            return true;
        }
    }
    for (const auto& bound : gp.bounds) {
        if (is_allocator_bound_name(bound)) {
            return true;
        }
    }
    return false;
}

bool is_allocator_type(const Function& fn, const Type& raw) {
    const Type* cur = &raw;
    while (cur && (cur->reference() || cur->form == Type::Optional || cur->form == Type::Owner)) {
        cur = cur->element.get();
    }
    if (!cur) {
        return false;
    }
    if (cur->form == Type::Named) {
        const auto name = cur->name.str();
        if (name == "AllocRef" || name == "std.memory.alloc_ref.AllocRef" || name == "Allocator" ||
            name == "std.memory.Allocator" || name.ends_with("Allocator")) {
            return true;
        }
    }
    if (cur->form == Type::Parameter || cur->form == Type::Named) {
        const auto param_name = cur->name.str();
        for (const auto& gp : fn.generics) {
            if (gp.name == param_name && generic_param_is_allocator(gp)) {
                return true;
            }
        }
        for (const auto& gp : fn.owner_bounds) {
            if (gp.name == param_name && generic_param_is_allocator(gp)) {
                return true;
            }
        }
    }
    if (cur->args) {
        for (const auto& arg : *cur->args) {
            if (!arg.value && is_allocator_type(fn, arg.type)) {
                return true;
            }
        }
    }
    return false;
}

bool has_allocator_param(const Function& fn) {
    if (std::any_of(fn.parameters.begin(), fn.parameters.end(),
                    [&](const Parameter& p) { return is_allocator_type(fn, p.type); })) {
        return true;
    }
    for (size_t i = fn.owner_generics; i < fn.generics.size(); ++i) {
        if (generic_param_is_allocator(fn.generics[i])) {
            return true;
        }
    }
    return false;
}

bool is_constructor_name(std::string_view full_name) {
    const size_t dot = full_name.rfind('.');
    if (dot == std::string_view::npos) {
        return false;
    }
    const auto member = full_name.substr(dot + 1);
    if (member == "new" || member == "default" || member == "empty" || member == "create" ||
        member == "make" || member == "build" || member == "init") {
        return true;
    }
    return (member == "from" || member.starts_with("from_")) &&
           member.find("_in") == std::string_view::npos;
}

} // namespace

std::vector<Diagnostic> check_conventions(const Program& program,
                                          const std::filesystem::path& /*std_root*/) {
    std::vector<Diagnostic> out;
    if (program.units.empty()) {
        return out;
    }
    ContractIndex contracts = build_contract_index(program);
    const auto& package = program.units[0]->package_id;
    const bool entry_is_std = program.units[0]->shipped_std;
    for (const auto& unit : program.units) {
        if (!unit || unit->package_id != package || (unit->shipped_std && !entry_is_std)) {
            continue;
        }
        for (const auto& fn : unit->module.functions) {
            if (fn.test || !fn.destructor_target.empty() || fn.closure || fn.instance ||
                fn.placeholder || fn.receiver) {
                continue;
            }
            if (!is_constructor_name(fn.name) || has_allocator_param(fn)) {
                continue;
            }
            const auto card = derive_contract(program, *unit, fn, &contracts);
            if (card.alloc != ContractLevel::No) {
                const auto loc = unit->source->locate(fn.span);
                out.push_back(Diagnostic{
                    "LD040",
                    unit->source->path + ":" + std::to_string(loc.start.first) + ":" +
                        std::to_string(loc.start.second) +
                        ": hidden heap allocation in constructor '" + fn.name +
                        "' (alloc=" + std::string(contract_level_name(card.alloc)) +
                        "): `T.new()` should not hide allocation; use explicit `new T`, pass an "
                        "`AllocRef`/`Allocator` parameter (`_in`), or initialize without "
                        "allocating",
                    fn.span, loc});
            }
        }
    }
    std::stable_sort(out.begin(), out.end(), [](const Diagnostic& a, const Diagnostic& b) {
        const size_t la = a.location ? a.location->start.first : 0;
        const size_t lb = b.location ? b.location->start.first : 0;
        if (la != lb) {
            return la < lb;
        }
        return a.span.start < b.span.start;
    });
    return out;
}

} // namespace crux::doc
