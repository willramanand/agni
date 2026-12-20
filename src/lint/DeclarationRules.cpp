#include "lint/DeclarationRules.hpp"

#include "capability_graph.hpp"
#include "diagnostic_rules.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "language/Capabilities.hpp"
#include "language/LangItems.hpp"
#include "lint/SafetyComments.hpp"
#include "lint/SourceIndex.hpp"
#include "lint/UnitRules.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Agni {
namespace {

Span marker_removal_span(std::string_view text, const ConformanceDecl& decl) {
    if (decl.statement && decl.statement_span.m_Start < decl.statement_span.m_End &&
        decl.statement_span.m_End <= text.size()) {
        return decl.statement_span;
    }
    if (decl.span.m_Start >= decl.span.m_End || decl.span.m_End > text.size()) {
        return {};
    }
    size_t after = decl.span.m_End;
    while (after < text.size() && (text[after] == ' ' || text[after] == '\t')) {
        ++after;
    }
    if (after < text.size() && text[after] == ',') {
        ++after;
        while (after < text.size() && (text[after] == ' ' || text[after] == '\t')) {
            ++after;
        }
        return {decl.span.m_Start, after};
    }
    size_t before = decl.span.m_Start;
    while (before > 0 && (text[before - 1] == ' ' || text[before - 1] == '\t')) {
        --before;
    }
    if (before > 0 && text[before - 1] == ',') {
        --before;
        while (before > 0 && (text[before - 1] == ' ' || text[before - 1] == '\t')) {
            --before;
        }
        return {before, decl.span.m_End};
    }
    if (before >= 4 && text.substr(before - 4, 4) == "impl" &&
        (before == 4 || !word_byte(text[before - 5]))) {
        size_t start = before - 4;
        if (start > 0 && (text[start - 1] == ' ' || text[start - 1] == '\t')) {
            --start;
        }
        return {start, decl.span.m_End};
    }
    return decl.span;
}

} // namespace

void unsafe_marker_safety(const Unit& unit, const SourceIndex& index,
                          const std::vector<Span>& merged_inactive, std::vector<Diagnostic>& out) {
    const auto& module = unit.module;
    const auto& source = *unit.source;
    for (const auto& decl : module.conformances) {
        if (decl.poisoned || decl.negated || !decl.unsafe_marker ||
            span_is_inactive(merged_inactive, decl.span)) {
            continue;
        }
        Span anchor = decl.target_span.m_Start < decl.span.m_Start ? decl.target_span : decl.span;
        Span owner_doc{};
        if (decl.owner && !decl.statement) {
            if (decl.owner_enumeration && *decl.owner < module.enumerations.size()) {
                owner_doc = module.enumerations[*decl.owner].doc;
                anchor = module.enumerations[*decl.owner].span;
            } else if (!decl.owner_enumeration && *decl.owner < module.structures.size()) {
                owner_doc = module.structures[*decl.owner].doc;
                anchor = module.structures[*decl.owner].span;
            }
        }
        const std::string target_name = decl.target.name.str();
        check_safety_target(source, index, anchor, {}, owner_doc, "unsafe-marker",
                            "untagged `impl unsafe " + decl.interface_type.name + "` on '" +
                                target_name + "'; add a `/// SAFETY(<class>): ...` comment",
                            out);
    }
}

void redundant_marker_overrides(const Unit& unit, std::vector<Diagnostic>& out) {
    const auto& module = unit.module;
    const auto& text = unit.source->m_Text;
    for (const auto& decl : module.conformances) {
        if (decl.poisoned || decl.negated || !decl.unsafe_marker || decl.interface_type.args) {
            continue;
        }
        const std::string& path = decl.interface_type.name;
        if (path != "Share" && path != "Transfer" && path != "ReloadSafe") {
            continue;
        }
        const CapProp prop = path == "Share"      ? CapProp::Share
                             : path == "Transfer" ? CapProp::Transfer
                                                  : CapProp::ReloadSafe;
        const std::string target = decl.target.name.str();
        bool redundant = false;
        if (decl.owner && !decl.statement) {
            if (decl.owner_enumeration && *decl.owner < module.enumerations.size()) {
                redundant = marker_override_is_redundant(module.enumerations[*decl.owner], prop);
            } else if (!decl.owner_enumeration && *decl.owner < module.structures.size()) {
                redundant = marker_override_is_redundant(module.structures[*decl.owner], prop);
            }
        } else {
            for (const auto& s : module.structures) {
                if (s.name == target) {
                    redundant = marker_override_is_redundant(s, prop);
                    break;
                }
            }
            if (!redundant) {
                for (const auto& e : module.enumerations) {
                    if (e.name == target) {
                        redundant = marker_override_is_redundant(e, prop);
                        break;
                    }
                }
            }
        }
        if (!redundant) {
            continue;
        }
        const Span fix_span = marker_removal_span(text, decl);
        Diagnostic d;
        d.m_Code = diagnostic_rules::capability_redundant_unsafe.code;
        d.m_Message = "redundant `impl unsafe ";
        d.m_Message += path;
        d.m_Message += "` on '";
        d.m_Message += target;
        d.m_Message += "' (the type satisfies `";
        d.m_Message += path;
        d.m_Message += "` structurally)";
        d.m_Span = fix_span.m_Start < fix_span.m_End ? fix_span : decl.span;
        d.m_Location = unit.source->Locate(d.m_Span);
        if (fix_span.m_Start < fix_span.m_End) {
            d.m_Fix = std::string{};
        }
        auto& facts = d.m_Facts.emplace();
        facts.m_Kind = diagnostic_rules::capability_redundant_unsafe.kind;
        facts.m_Rule = diagnostic_rules::capability_redundant_unsafe.name;
        facts.m_Operation = "declare-marker";
        facts.m_Place = target;
        facts.m_Notes.push_back("Remove `impl unsafe " + path +
                              "`; the marker is already satisfied structurally.");
        out.push_back(std::move(d));
    }
}

void check_redundant_from_unit(const Unit& unit, std::vector<Diagnostic>& out) {
    if (!unit.source) {
        return;
    }
    const auto& source = *unit.source;
    const std::string& text = source.m_Text;
    auto is_ident_start = [](char c) {
        const unsigned char u = static_cast<unsigned char>(c);
        return (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || u == '_';
    };
    auto is_ident_cont = [&](char c) {
        const unsigned char u = static_cast<unsigned char>(c);
        return is_ident_start(c) || (u >= '0' && u <= '9');
    };
    auto find_from_removal_span = [&](const Function& f) -> std::optional<Span> {
        if (f.borrow_from.empty() || f.span.m_Start >= f.span.m_End || f.span.m_End > text.size()) {
            return std::nullopt;
        }
        size_t limit = f.span.m_End;
        if (f.body && f.body->span.m_Start > f.span.m_Start && f.body->span.m_Start <= f.span.m_End) {
            limit = f.body->span.m_Start;
        }
        size_t pos = f.span.m_Start;
        auto skip_ws_and_trivia = [&]() {
            while (pos < limit) {
                const char ch = text[pos];
                if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
                    ++pos;
                    continue;
                }
                if (pos + 1 < limit && ch == '/' && text[pos + 1] == '/') {
                    pos += 2;
                    while (pos < limit && text[pos] != '\n') {
                        ++pos;
                    }
                    continue;
                }
                if (pos + 1 < limit && ch == '/' && text[pos + 1] == '*') {
                    pos += 2;
                    while (pos + 1 < limit && !(text[pos] == '*' && text[pos + 1] == '/')) {
                        ++pos;
                    }
                    pos = (pos + 1 < limit) ? (pos + 2) : limit;
                    continue;
                }
                break;
            }
        };
        auto skip_string_or_char = [&](char quote) {
            ++pos;
            while (pos < limit) {
                if (text[pos] == '\\' && pos + 1 < limit) {
                    pos += 2;
                    continue;
                }
                if (text[pos] == quote) {
                    ++pos;
                    break;
                }
                ++pos;
            }
        };

        // Locate `fn` at depth 0, then advance past its parameter list `(...)`.
        size_t depth = 0;
        bool seen_fn = false;
        bool in_params = false;
        bool after_params = false;
        while (pos < limit) {
            skip_ws_and_trivia();
            if (pos >= limit) {
                break;
            }
            const char c = text[pos];
            if (c == '"' || c == '\'') {
                skip_string_or_char(c);
                continue;
            }
            if (c == '(' || c == '[' || c == '{') {
                if (seen_fn && !in_params && !after_params && depth == 0 && c == '(') {
                    in_params = true;
                }
                ++depth;
                ++pos;
                continue;
            }
            if (c == ')' || c == ']' || c == '}') {
                if (depth > 0) {
                    --depth;
                    if (in_params && depth == 0 && c == ')') {
                        in_params = false;
                        after_params = true;
                        ++pos;
                        break;
                    }
                }
                ++pos;
                continue;
            }
            if (is_ident_start(c)) {
                const size_t start = pos;
                while (pos < limit && is_ident_cont(text[pos])) {
                    ++pos;
                }
                if (!seen_fn && depth == 0 && text.compare(start, pos - start, "fn") == 0) {
                    seen_fn = true;
                }
                continue;
            }
            ++pos;
        }
        if (!after_params) {
            return std::nullopt;
        }

        // Between `)` and `{`/`;`, find the top-level `from <borrow_from>` clause.
        depth = 0;
        std::optional<Span> found;
        while (pos < limit) {
            skip_ws_and_trivia();
            if (pos >= limit) {
                break;
            }
            const char c = text[pos];
            if (c == '"' || c == '\'') {
                skip_string_or_char(c);
                continue;
            }
            if (c == '(' || c == '[' || c == '{') {
                ++depth;
                ++pos;
                continue;
            }
            if (c == ')' || c == ']' || c == '}') {
                if (depth > 0) {
                    --depth;
                }
                ++pos;
                continue;
            }
            if (!is_ident_start(c)) {
                ++pos;
                continue;
            }
            const size_t kw_start = pos;
            while (pos < limit && is_ident_cont(text[pos])) {
                ++pos;
            }
            if (depth == 0 && text.compare(kw_start, pos - kw_start, "from") == 0) {
                const size_t saved = pos;
                skip_ws_and_trivia();
                if (pos < limit && is_ident_start(text[pos])) {
                    const size_t id_start = pos;
                    while (pos < limit && is_ident_cont(text[pos])) {
                        ++pos;
                    }
                    if (text.compare(id_start, pos - id_start, f.borrow_from) == 0) {
                        bool all_matched = true;
                        for (const auto& extra_name : f.borrow_from_more) {
                            skip_ws_and_trivia();
                            if (pos >= limit || text[pos] != ',') {
                                all_matched = false;
                                break;
                            }
                            ++pos;
                            skip_ws_and_trivia();
                            if (pos >= limit || !is_ident_start(text[pos])) {
                                all_matched = false;
                                break;
                            }
                            const size_t extra_start = pos;
                            while (pos < limit && is_ident_cont(text[pos])) {
                                ++pos;
                            }
                            if (text.compare(extra_start, pos - extra_start, extra_name) != 0) {
                                all_matched = false;
                                break;
                            }
                        }
                        if (all_matched) {
                            size_t rm_start = kw_start;
                            while (rm_start > f.span.m_Start &&
                                   (text[rm_start - 1] == ' ' || text[rm_start - 1] == '\t')) {
                                --rm_start;
                            }
                            found = Span{rm_start, pos};
                            continue;
                        }
                    }
                }
                pos = saved;
            }
        }
        return found;
    };

    std::vector<std::pair<size_t, size_t>> seen_spans;
    auto check_fn = [&](const Function& f) {
        if (f.poisoned || f.placeholder || f.instance || f.async_body != nullptr ||
            f.default_body_template || f.default_template != nullptr ||
            f.dyn_interface != nullptr || !f.destructor_target.empty() || f.borrow_from.empty() ||
            !f.borrow_from_fields.empty() || !f.result.contains_borrow()) {
            return;
        }
        if (std::ranges::any_of(f.borrow_from_more, [](const std::string& name) {
                return name.find('.') != std::string::npos;
            })) {
            return;
        }
        std::vector<std::string> explicit_names;
        explicit_names.reserve(1 + f.borrow_from_more.size());
        explicit_names.push_back(f.borrow_from);
        explicit_names.insert(explicit_names.end(), f.borrow_from_more.begin(),
                              f.borrow_from_more.end());

        const bool has_borrowed_self = f.receiver && !f.parameters.empty() &&
                                       f.parameters[0].name == "self" &&
                                       f.parameters[0].type.contains_borrow();
        bool redundant = false;
        if (has_borrowed_self) {
            redundant = explicit_names.size() == 1 && explicit_names[0] == "self" &&
                        (!f.borrow_source || *f.borrow_source == 0);
        } else {
            std::vector<size_t> borrowed_indices;
            for (size_t idx = 0; idx < f.parameters.size(); ++idx) {
                if (f.parameters[idx].type.contains_borrow()) {
                    borrowed_indices.push_back(idx);
                }
            }
            if (explicit_names.size() == 1) {
                redundant = (borrowed_indices.size() == 1) &&
                            f.parameters[borrowed_indices[0]].name == f.borrow_from &&
                            (!f.borrow_source || *f.borrow_source == borrowed_indices[0]);
            } else if (!borrowed_indices.empty() &&
                       explicit_names.size() == borrowed_indices.size()) {
                // L-OWN.7 union default: multi-input `from a, b, ...` is redundant when the
                // explicit parameter set equals all borrowed inputs of `f`.
                std::set<size_t> expected_set(borrowed_indices.begin(), borrowed_indices.end());
                std::set<size_t> explicit_set;
                bool all_matched = true;
                for (const auto& name : explicit_names) {
                    bool matched = false;
                    for (const size_t bi : borrowed_indices) {
                        if (f.parameters[bi].name == name) {
                            explicit_set.insert(bi);
                            matched = true;
                            break;
                        }
                    }
                    if (!matched) {
                        all_matched = false;
                        break;
                    }
                }
                redundant = all_matched && explicit_set == expected_set;
            }
        }
        if (!redundant) {
            return;
        }
        const auto rm = find_from_removal_span(f);
        if (!rm || rm->m_Start >= rm->m_End) {
            return;
        }
        const auto key = std::pair<size_t, size_t>{rm->m_Start, rm->m_End};
        if (std::find(seen_spans.begin(), seen_spans.end(), key) != seen_spans.end()) {
            return;
        }
        seen_spans.push_back(key);

        std::string clause = f.borrow_from;
        for (const auto& extra : f.borrow_from_more) {
            clause += ", ";
            clause += extra;
        }

        Diagnostic d;
        d.m_Code = diagnostic_rules::borrow_redundant_from.code;
        d.m_Message = "redundant `from " + clause + "` matches the default borrowed source";
        d.m_Span = *rm;
        d.m_Location = source.Locate(d.m_Span);
        d.m_Fix = std::string{};
        auto& facts = d.m_Facts.emplace();
        facts.m_Kind = diagnostic_rules::borrow_redundant_from.kind;
        facts.m_Rule = diagnostic_rules::borrow_redundant_from.name;
        facts.m_Operation = "declare-source";
        facts.m_Place = clause;
        facts.m_Notes.push_back(
            "Remove `from " + clause + "`; this borrowed result already defaults to " +
            (f.borrow_from_more.empty() ? ("`" + clause + "`")
                                        : std::string("the union of all borrowed inputs")) +
            ".");
        out.push_back(std::move(d));
    };

    for (const auto& f : unit.module.functions) {
        check_fn(f);
    }
    for (const auto& iface : unit.module.interfaces) {
        if (!iface.poisoned && !iface.placeholder) {
            for (const auto& req : iface.requirements) {
                check_fn(req);
            }
        }
    }
}

void check_deref_shadow_unit(const Program& program, const Unit& unit,
                             const std::unordered_set<const Function*>& conformance_fns,
                             std::vector<Diagnostic>& out) {
    const Interface* deref_iface = program.lang_interface(LangItem::Deref);
    const Interface* deref_mut_iface = program.lang_interface(LangItem::DerefMut);
    if (!deref_iface && !deref_mut_iface) {
        return;
    }
    const Source& source = *unit.source;
    const auto resolve_target = [&](const std::string& key) -> std::optional<Type> {
        for (const Interface* iface : {deref_iface, deref_mut_iface}) {
            if (!iface) {
                continue;
            }
            if (const auto it = program.associated_types.find({iface, key});
                it != program.associated_types.end()) {
                if (const auto tit = it->second.find("Target"); tit != it->second.end()) {
                    return tit->second;
                }
            }
        }
        return std::nullopt;
    };
    const auto collect_target_members = [&](const Structure& owner_st, const Type& root_target) {
        std::unordered_map<std::string, std::string> members;
        std::unordered_set<std::string> visited;
        Type cur = root_target;
        for (size_t hop = 0; hop < 8; ++hop) {
            while (cur.reference() || cur.form == Type::Owner) {
                cur = *cur.element;
            }
            if (cur.form == Type::Parameter) {
                for (const auto& gp : owner_st.generics) {
                    if (gp.name == cur.name.str()) {
                        for (const auto& [_, iface] : gp.interfaces) {
                            if (iface) {
                                for (const auto& req : iface->requirements) {
                                    members.try_emplace(req.name, iface->name);
                                }
                            }
                        }
                    }
                }
                break;
            }
            if (cur.form != Type::Named || !visited.insert(cur.name.str()).second) {
                break;
            }
            if (program.structures) {
                if (const auto sit = program.structures->find(cur.name);
                    sit != program.structures->end()) {
                    const Structure* st = sit->second;
                    const Structure* base_st = st->instance_of ? st->instance_of : st;
                    for (const auto& f : st->fields) {
                        members.try_emplace(f.name, base_st->name);
                    }
                    const std::string prefix = base_st->name + '.';
                    for (const auto& u : program.units) {
                        if (!u || u->module.name != base_st->module_name) {
                            continue;
                        }
                        for (const auto& fn : u->module.functions) {
                            if (fn.receiver && fn.name.starts_with(prefix) &&
                                !fn.conformance_qualifier && !conformance_fns.contains(&fn)) {
                                members.try_emplace(fn.name.substr(prefix.size()), base_st->name);
                            }
                        }
                    }
                    for (const auto* table :
                         {st->interface_methods.get(),
                          base_st != st ? base_st->interface_methods.get() : nullptr}) {
                        if (table) {
                            for (const auto& [mname, _] : *table) {
                                members.try_emplace(mname, base_st->name);
                            }
                        }
                    }
                    const auto next = resolve_target(base_st->type.name.str());
                    if (!next) {
                        break;
                    }
                    cur = *next;
                    continue;
                }
            }
            break;
        }
        return members;
    };
    const auto emit_shadow = [&](Span span, const std::string& outer_name,
                                 const std::string& member_name, const std::string& target_name,
                                 bool is_method) {
        Diagnostic d;
        d.m_Code = diagnostic_rules::shadow_deref_member.code;
        d.m_Message = std::string(is_method ? "method `" : "field `") + outer_name + '.' +
                    member_name + "` shadows `" + target_name + '.' + member_name +
                    "` through deref; the outer member wins";
        d.m_Span = span;
        d.m_Location = source.Locate(span);
        auto& facts = d.m_Facts.emplace();
        facts.m_Kind = diagnostic_rules::shadow_deref_member.kind;
        facts.m_Rule = diagnostic_rules::shadow_deref_member.name;
        facts.m_Operation = is_method ? "declare-method" : "declare-field";
        facts.m_Place = outer_name + '.' + member_name;
        facts.m_Notes.push_back("Rename the outer member if forwarding through deref was intended.");
        out.push_back(std::move(d));
    };
    for (const auto& st : unit.module.structures) {
        if (st.poisoned || st.closure || st.tuple || st.instance_of) {
            continue;
        }
        const auto target_opt = resolve_target(st.type.name.str());
        if (!target_opt) {
            continue;
        }
        const auto target_members = collect_target_members(st, *target_opt);
        if (target_members.empty()) {
            continue;
        }
        for (const auto& f : st.fields) {
            if (const auto hit = target_members.find(f.name); hit != target_members.end()) {
                emit_shadow(f.span, st.name, f.name, hit->second, false);
            }
        }
        const std::string prefix = st.name + '.';
        for (const auto& f : unit.module.functions) {
            if (!f.receiver || !f.name.starts_with(prefix) || f.poisoned ||
                f.conformance_statement.has_value() || f.conformance_qualifier.has_value() ||
                !f.also_implements.empty() || conformance_fns.contains(&f)) {
                continue;
            }
            const std::string mname = f.name.substr(prefix.size());
            if (const auto hit = target_members.find(mname); hit != target_members.end()) {
                emit_shadow(find_decl_name_span(source, f.span, f.name, "fn"), st.name, mname,
                            hit->second, true);
            }
        }
    }
}

} // namespace Agni
