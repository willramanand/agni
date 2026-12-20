#include "sema/CheckerInternal.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace crux {

void Checker::check_match_subpattern(MatchArm& arm, MatchPattern& pat, const Type& expected_type,
                            bool borrowed, Type::Form ref_form, const std::vector<size_t>& path,
                            bool& refutable, std::vector<std::string>& out_bindings) {
    switch (pat.kind) {
    case MatchPattern::Kind::Wildcard:
        if (!borrowed) {
            if (expected_type.contains_linear()) {
                FailUnconsumed(program, s, expected_type, "a linear value cannot be bound to `_`",
                                pat.span);
                return;
            }
            if (expected_type.contains_result()) {
                fail_nonthrowing(
                    s, "E0301",
                    "a nested result must be bound and handled or explicitly discarded", pat.span);
                return;
            }
            if (MayNeedDrop(expected_type)) {
                arm.drop_paths.emplace_back(path, expected_type);
            }
        }
        return;
    case MatchPattern::Kind::Binding: {
        const Type binding_type =
            borrowed ? Type::compose(ref_form, expected_type) : expected_type;
        ChargeValueResults(program, s, binding_type, pat.span);
        if (aborted()) {
            return;
        }
        out_bindings.push_back(pat.name);
        arm.field_paths.push_back(path);
        arm.types.push_back(binding_type);
        arm.symbols.push_back(symbols_.Bind(pat.name, binding_type, false, pat.span));
        return;
    }
    case MatchPattern::Kind::Bool:
        if (expected_type != Type{"bool"}) {
            fail_nonthrowing(
                s, "E0102",
                "boolean pattern cannot match a '" + display_type(expected_type) + "' value",
                pat.span);
            return;
        }
        refutable = true;
        arm.field_tests.push_back({path, {}, expected_type, true, pat.bool_val, pat.span});
        return;
    case MatchPattern::Kind::Value: {
        refutable = true;
        auto ranges = validate_subpattern_values(expected_type, pat.values);
        if (aborted()) {
            return;
        }
        arm.field_tests.push_back(
            {path, std::move(ranges), expected_type, false, false, pat.span});
        return;
    }
    case MatchPattern::Kind::Tuple: {
        const Structure* tup = TupleStructure(program, expected_type);
        if (!tup) {
            fail_nonthrowing(
                s, "E0102",
                "tuple pattern requires a tuple value, found " + display_type(expected_type),
                pat.span);
            return;
        }
        const bool arity_ok =
            pat.rest ? (tup->fields.size() >= pat.arity) : (tup->fields.size() == pat.arity);
        if (!arity_ok) {
            fail_nonthrowing(s, "E0102",
                             "tuple pattern has " + std::to_string(pat.arity) +
                                 (pat.rest ? "+ elements" : " elements") + ", but the tuple has " +
                                 std::to_string(tup->fields.size()),
                             pat.span);
            return;
        }
        std::vector<bool> listed(tup->fields.size(), false);
        for (const auto& entry : pat.entries) {
            const size_t idx = std::stoul(entry.key);
            listed[idx] = true;
            auto next_path = path;
            next_path.push_back(idx);
            check_match_subpattern(arm, *entry.sub, tup->fields[idx].type, borrowed, ref_form,
                                   next_path, refutable, out_bindings);
            if (aborted()) {
                return;
            }
        }
        for (size_t i = 0; i < tup->fields.size() && !borrowed; ++i) {
            if (listed[i]) {
                continue;
            }
            const auto& f = tup->fields[i];
            if (f.type.contains_linear()) {
                FailUnconsumed(program, s, f.type, "`..` cannot drop a linear tuple element; bind it",
                                pat.span);
                return;
            }
            if (f.type.contains_result()) {
                fail_nonthrowing(s, "E0301",
                                 "`..` cannot drop a tuple element holding a result; bind it",
                                 pat.span);
                return;
            }
            if (MayNeedDrop(f.type)) {
                auto drop_path = path;
                drop_path.push_back(i);
                arm.drop_paths.emplace_back(std::move(drop_path), f.type);
            }
        }
        return;
    }
    case MatchPattern::Kind::Struct: {
        const auto found = expected_type.form == Type::Named && expected_type.traits &&
                                   !expected_type.traits->enumeration
                               ? program.structures->find(expected_type.name)
                               : program.structures->end();
        if (found == program.structures->end() || found->second->tuple) {
            fail_nonthrowing(
                s, "E0102",
                "struct pattern requires a struct value, found " + display_type(expected_type),
                pat.span);
            return;
        }
        const Structure& structure = *found->second;
        if (pat.struct_type) {
            const Structure& base = structure.instance_of ? *structure.instance_of : structure;
            if (const auto info = FindDeprecation(base.annotations)) {
                EmitDeprecationWarning(program, unit, s, pat.span, base.name, *info, &base);
            }
        }
        if (pat.struct_type) {
            std::string_view written = pat.struct_type->name.str();
            if (const auto cut = written.find_last_of(":."); cut != std::string_view::npos) {
                written.remove_prefix(cut + 1);
            }
            bool same = written == structure.name;
            if (same && pat.struct_type->args) {
                const Type resolved =
                    ResolveLocalType(program, unit, scopes, *pat.struct_type, pat.span);
                if (aborted()) {
                    return;
                }
                same = resolved.name == expected_type.name;
            }
            if (!same) {
                fail_nonthrowing(s, "E0102",
                                 "this pattern matches '" + pat.struct_type->name.str() +
                                     "', but the value is " + display_type(expected_type),
                                 pat.span);
                return;
            }
        }
        const bool foreign = structure.module_name != module.name;
        if (!borrowed && foreign && (structure.linear || expected_type.traits->linear_root)) {
            FailForeignDestructure(program, s,
                expected_type,
                "a linear struct can be destructured only in its defining module", pat.span);
            return;
        }
        if (!borrowed && foreign && structure.has_destructor()) {
            fail_nonthrowing(s, "E0206",
                             "destructuring '" + structure.name +
                                 "' would skip its destructor; only its defining module may",
                             pat.span);
            return;
        }
        std::vector<bool> listed(structure.fields.size(), false);
        for (const auto& entry : pat.entries) {
            const auto it = std::ranges::find_if(
                structure.fields, [&](const Field& f) { return f.name == entry.key; });
            if (it == structure.fields.end()) {
                fail_nonthrowing(s, "E0102",
                                 "struct '" + structure.name + "' has no field '" + entry.key +
                                     '\'',
                                 entry.span);
                return;
            }
            const size_t idx = static_cast<size_t>(it - structure.fields.begin());
            if (foreign && (!it->public_symbol ||
                            PackageHidden(program, unit, *it, structure.module_name))) {
                fail_nonthrowing(s, "E0111",
                                 "field '" + entry.key + "' is private to module " +
                                     structure.module_name,
                                 entry.span);
                return;
            }
            if (listed[idx]) {
                fail_nonthrowing(s, "E0102", "field '" + entry.key + "' is listed twice",
                                 entry.span);
                return;
            }
            WarnFieldDeprecated(program, unit, s, structure, idx, entry.span);
            if (entry.sub->kind != MatchPattern::Kind::Binding ||
                entry.sub->name != entry.key) {
                if (const auto* owner = FindUnitByModule(program, structure.module_name)) {
                    IndexLink(program, s, entry.span, describe(*owner, structure, *it));
                }
            }
            listed[idx] = true;
            auto next_path = path;
            next_path.push_back(idx);
            check_match_subpattern(arm, *entry.sub, it->type, borrowed, ref_form, next_path,
                                   refutable, out_bindings);
            if (aborted()) {
                return;
            }
        }
        for (size_t i = 0; i < structure.fields.size(); ++i) {
            if (listed[i]) {
                continue;
            }
            const auto& f = structure.fields[i];
            if (!pat.rest) {
                fail_nonthrowing(s, "E0102",
                                 "the pattern does not list field '" + f.name + "' of '" +
                                     structure.name + "'; bind it or end with `..`",
                                 pat.span);
                return;
            }
            if (!borrowed && f.type.contains_linear()) {
                FailUnconsumed(program, s, f.type, "`..` cannot drop the linear field; bind it", pat.span);
                return;
            }
            if (!borrowed && f.type.contains_result()) {
                fail_nonthrowing(s, "E0301",
                                 "`..` cannot drop a field holding a result; bind it", pat.span);
                return;
            }
            if (!borrowed && MayNeedDrop(f.type)) {
                auto drop_path = path;
                drop_path.push_back(i);
                arm.drop_paths.emplace_back(std::move(drop_path), f.type);
            }
        }
        return;
    }
    case MatchPattern::Kind::Variant:
        check_variant_subpattern(arm, pat, expected_type, borrowed, ref_form, path, refutable,
                                 out_bindings);
        return;
    }
}
// A variant sub-pattern (`.v`, `.v { f: p }`, `ok(p)`, `err(p)`): a tag test at `path`, then
// its payload fields as sub-patterns below `path + [match_variant_step | v, field]`. The
// rules of a variant arm apply (result form, destructor E0206, omitted payload fields).
void Checker::check_variant_subpattern(MatchArm& arm, MatchPattern& pat, const Type& expected_type,
                              bool borrowed, Type::Form ref_form,
                              const std::vector<size_t>& path, bool& refutable,
                              std::vector<std::string>& out_bindings) {
    const bool positional = pat.name.front() != '.';
    const std::string written = positional ? '.' + pat.name : pat.name;
    refutable = true;
    if (const auto* d = DistinctStructure(program, expected_type); d && d->c_enum) {
        // An open c enum element matches its raw value (a `_` arm stays required: E0310).
        const auto [_, member] = c_enum_member(written, expected_type);
        if (!member || positional || !pat.entries.empty()) {
            fail_nonthrowing(s, "E0100",
                             "c enum '" + d->name + "' has no constant '" + written.substr(1) +
                                 "'",
                             pat.span);
            return;
        }
        pat.values.clear();
        MatchValuePattern value;
        value.span = pat.span;
        value.low = c_enum_literal(*member, pat.span);
        pat.values.push_back(std::move(value));
        auto ranges = validate_subpattern_values(d->fields[0].type, pat.values);
        if (aborted()) {
            return;
        }
        arm.field_tests.push_back(
            {path, std::move(ranges), d->fields[0].type, false, false, pat.span});
        return;
    }
    if (!expected_type.traits || !expected_type.traits->enumeration ||
        expected_type.form == Type::Optional) {
        fail_nonthrowing(s, "E0102",
                         "variant pattern '" + written.substr(1) +
                             "' requires an enum value, found " + display_type(expected_type),
                         pat.span);
        return;
    }
    if ((expected_type.form == Type::Result) != positional) {
        fail_nonthrowing(s, "E0102",
                         "result patterns use ok(...) / err(...); enum patterns use .variant",
                         pat.span);
        return;
    }
    const auto variant = variant_named(written, pat.span, expected_type);
    if (aborted() || !variant) {
        return;
    }
    const Enumeration& enumeration = *variant->first;
    const size_t index = variant->second;
    WarnVariantDeprecated(program, unit, s, enumeration, index, pat.span);
    links_.IndexVariant(written, pat.span, enumeration, index);
    if (!borrowed && enumeration.has_destructor()) {
        fail_nonthrowing(s, "E0206",
                         "cannot match '" + enumeration.name +
                             "' by value: it has a custom destructor (match a borrow instead)",
                         pat.span);
        return;
    }
    const auto& payload = enumeration.variants[index].fields;
    if (positional && pat.entries.size() != payload.size()) {
        fail_nonthrowing(s, "E0102", "result pattern payload count does not match its variant",
                         pat.span);
        return;
    }
    arm.field_tests.push_back({path, {}, expected_type, false, false, pat.span, true, index});
    std::vector<bool> listed(payload.size(), false);
    for (const auto& entry : pat.entries) {
        const auto [field, at] = variant_field(enumeration, index, entry.key, entry.span);
        if (aborted() || !field) {
            return;
        }
        if (listed[at]) {
            fail_nonthrowing(s, "E0101", "duplicate payload field in match pattern", entry.span);
            return;
        }
        listed[at] = true;
        auto next_path = path;
        next_path.push_back(MatchArm::match_variant_step | index);
        next_path.push_back(at);
        check_match_subpattern(arm, *entry.sub, field->type, borrowed, ref_form, next_path,
                               refutable, out_bindings);
        if (aborted()) {
            return;
        }
    }
    for (size_t i = 0; i < payload.size() && !borrowed; ++i) {
        if (listed[i]) {
            continue;
        }
        if (payload[i].type.contains_result()) {
            fail_nonthrowing(
                s, "E0301",
                "a result-bearing payload field cannot be omitted from a match pattern", pat.span);
            return;
        }
        if (payload[i].type.contains_linear()) {
            FailUnconsumed(program, s, payload[i].type,
                            "a linear payload field cannot be omitted from a match pattern",
                            pat.span);
            return;
        }
        if (MayNeedDrop(payload[i].type)) {
            auto drop_path = path;
            drop_path.push_back(MatchArm::match_variant_step | index);
            drop_path.push_back(i);
            arm.drop_paths.emplace_back(std::move(drop_path), payload[i].type);
        }
    }
}
void Checker::check_struct_match(Expr& e, const Type& type, bool borrowed, std::optional<Type> expected,
                        bool statement_context) {
    bool covered = false; // an irrefutable arm seen: later arms are unreachable (E0311)
    bool all_return = true;
    std::optional<Type> common = std::move(expected);
    const Type::Form ref_form = e.args[0]->type.form;
    const exhaustive::Space space(program);
    std::vector<exhaustive::Row> rows; // unguarded arms, for E0310
    for (auto& arm : e.arms) {
        if (covered) {
            fail_nonthrowing(s, "E0311", "a match arm after an exhaustive pattern is unreachable",
                             arm->span);
            return;
        }
        scopes.Push();
        struct ScopePop {
            decltype(scopes)& s;
            ~ScopePop() { s.Pop(); }
        } arm_scope{scopes};
        arm->field_paths.clear();
        arm->field_tests.clear();
        arm->drop_paths.clear();
        arm->symbols.clear();
        arm->types.clear();
        if (arm->wildcard) {
            if (!borrowed) {
                if (type.contains_result()) {
                    fail_nonthrowing(
                        s, "E0301",
                        "a catch-all cannot silently discard a result; bind and handle it",
                        arm->span);
                    return;
                } else if (type.contains_linear()) {
                    FailUnconsumed(program, s, type, "a catch-all cannot drop a linear value; bind it",
                                    arm->span);
                    return;
                }
            }
            if (!arm->guard) {
                covered = true;
                rows.push_back({exhaustive::Pat{}});
            }
        } else if (arm->is_struct_pattern && arm->pattern) {
            bool refutable = false;
            std::vector<std::string> leaf_bindings;
            check_match_subpattern(*arm, *arm->pattern, type, borrowed, ref_form, {}, refutable,
                                   leaf_bindings);
            if (aborted()) {
                return;
            }
            arm->bindings = std::move(leaf_bindings);
            if (!arm->guard) {
                covered = covered || !refutable;
                rows.push_back({space.Lower(*arm->pattern, type)});
            }
        } else {
            fail_nonthrowing(s, "E0102",
                             "a " + display_type(type) +
                                 " match expects a tuple, struct, or `_` pattern",
                             arm->span);
            return;
        }
        match_guard(*arm);
        if (aborted()) {
            return;
        }
        match_arm_body(*arm, common, statement_context, all_return, e.text == "if let");
        if (aborted()) {
            return;
        }
    }
    if (!covered) {
        if (const auto witness = space.Missing(rows, std::span(&type, 1))) {
            fail_nonthrowing(s, "E0310",
                             "match on '" + display_type(type) + "' is not exhaustive (missing `" +
                                 witness->front() + "`); add the missing arm or a `_` arm",
                             e.span);
            return;
        }
    }
    e.type = common.value_or(Type{"void"});
    e.terminates = all_return;
}
// D1107: `if c { a } else { b }` (parser if_expression, text "if") is a value match on the
// bool c: the then arm matches 1 (true), the else arm is the catch-all. Arms follow the value
// match rules (match_arm_body): one common type, `never` / leaving arms join any type.
void Checker::check_if_expression(Expr& e, std::optional<Type> expected) {
    e.statement_match = false;
    expression(e.args[0], Type{"bool"});
    if (aborted()) {
        return;
    }
    if (e.args[0]->type != Type{"bool"}) {
        fail_nonthrowing(s, "E0102",
                         "an `if` condition must be 'bool', found '" +
                             display_type(e.args[0]->type) + "'",
                         e.args[0]->span);
        return;
    }
    auto& then = *e.arms[0];
    then.values.clear(); // a generic instance re-checks a clone that has it
    {
        MatchArm::ValuePattern truth;
        truth.span = then.span;
        truth.low = make_expr();
        truth.low->kind = Expr::Integer;
        truth.low->text = "1";
        truth.low->span = then.span;
        truth.low->type = Type{"bool"};
        truth.low->constant = Wide{1};
        then.values.push_back(std::move(truth));
    }
    bool all_return = true;
    std::optional<Type> common = std::move(expected);
    const bool outer_form = std::exchange(if_statement_form_needed, false);
    const size_t forms = statement_forms.size();
    for (auto& arm : e.arms) {
        scopes.Push();
        match_arm_body(*arm, common, false, all_return, true);
        scopes.Pop();
        if (aborted()) {
            if_statement_form_needed = outer_form;
            return;
        }
    }
    // An arm whose value is a statement-form `if` (`else if ..`), or an `if` whose arms all
    // leave (`else if b { return 1; } else { return 2; }`), makes this one take it too.
    const bool nested = std::ranges::any_of(e.arms, [&](const auto& arm) {
        return arm->expr &&
               ((if_form(*arm->expr) && arm->expr->terminates) ||
                std::find(statement_forms.begin() + static_cast<std::ptrdiff_t>(forms),
                          statement_forms.end(), arm->expr.get()) != statement_forms.end());
    });
    if_arms_done(e, common, all_return,
                 std::exchange(if_statement_form_needed, outer_form) || nested);
}
// The end of an `if` expression's check: its type, and its statement form if it needs one.
void Checker::if_arms_done(Expr& e, const std::optional<Type>& common, bool all_return, bool form) {
    if (all_return && !common) {
        // D1119: no arm gives a value and none is expected, so the `if` has no type.
        fail_nonthrowing(
            s, "E0102",
            "every arm of this `if` expression leaves (`return` / `break` / a panic), so "
            "it has no value; write it as an `if (..) { .. } else { .. }` statement",
            e.span);
        return;
    }
    e.type = common.value_or(Type{"void"});
    e.terminates = all_return;
    if (form) {
        statement_forms.push_back(&e);
    }
}
// D1120: `if let name = optional { a } else { b }` (parser if_expression: text "if let",
// the then arm's one binding and no pattern) binds the payload like the `if let`
// statement (spec l.263: a borrowed scrutinee binds `&T` / `&mut T`). It always takes the
// statement form (`Stmt::IfLet` assigning the value).
bool Checker::if_let_name(const Expr& e) {
    if (e.kind != Expr::Match || e.text != "if let" || e.arms.size() != 2) {
        return false;
    }
    const auto& then = *e.arms[0];
    return then.bindings.size() == 1 && !then.pattern && !then.is_struct_pattern &&
           then.variant.empty() && then.values.empty() && !then.wildcard;
}
void Checker::check_if_let_name(Expr& e, std::optional<Type> expected) {
    e.statement_match = false;
    expression(e.args[0]);
    if (aborted()) {
        return;
    }
    const auto& scrutinee = e.args[0]->type;
    const bool borrowed = scrutinee.reference() && scrutinee.element->form == Type::Optional;
    if (scrutinee.form != Type::Optional && !borrowed) {
        fail_nonthrowing(s, "E0102",
                         "`if let " + e.arms[0]->bindings[0] +
                             " = ..` requires an optional scrutinee, found '" +
                             display_type(scrutinee) + "'",
                         e.args[0]->span);
        return;
    }
    const Type payload = borrowed ? Type::compose(scrutinee.form, *scrutinee.element->element)
                                  : *scrutinee.element;
    ChargeValueResults(program, s, payload, e.span);
    if (aborted()) {
        return;
    }
    bool all_return = true;
    std::optional<Type> common = std::move(expected);
    const bool outer_form = std::exchange(if_statement_form_needed, false);
    auto& then = *e.arms[0];
    scopes.Push();
    then.symbols = {symbols_.Bind(then.bindings[0], payload, false, then.span)};
    then.types = {payload};
    match_arm_body(then, common, false, all_return, true);
    scopes.Pop();
    if (aborted()) {
        if_statement_form_needed = outer_form;
        return;
    }
    scopes.Push();
    match_arm_body(*e.arms[1], common, false, all_return, true);
    scopes.Pop();
    if_statement_form_needed = outer_form;
    if (aborted()) {
        return;
    }
    if_arms_done(e, common, all_return, true);
}
E Checker::local_name(const std::string& name, int symbol, const Type& type, Span span) const {
    auto e = make_expr();
    e->kind = Expr::Name;
    e->text = name;
    e->symbol = symbol;
    e->type = type;
    e->span = span;
    e->is_place = true;
    e->mutable_place = true;
    return e;
}
bool Checker::if_form(const Expr& e) {
    return e.kind == Expr::Match && (e.text == "if" || e.text == "if let") &&
           e.arms.size() == 2;
}
// An arm's statements followed by what it does with its value (a never call stays a call).
S Checker::arm_block(MatchArm& arm, const ArmTarget& target) {
    auto block = make_stmt();
    block->kind = Stmt::Block;
    block->span = arm.span;
    if (arm.body) {
        for (auto& st : arm.body->statements) {
            block->statements.push_back(std::move(st));
        }
    }
    if (arm.expr) {
        E value = std::move(arm.expr);
        const Span span = value->span;
        if (if_form(*value)) {
            block->statements.push_back(if_statement(*value, target));
        } else if (arm.terminates || target.kind == ArmTarget::Discard) {
            auto st = make_stmt();
            st->kind = arm.terminates ? Stmt::Expression : Stmt::Discard;
            st->span = span;
            st->expr = std::move(value);
            block->statements.push_back(std::move(st));
        } else {
            auto st = make_stmt();
            st->kind = Stmt::Assign;
            st->op = "=";
            st->span = span;
            st->type = target.type;
            st->place = local_name(target.name, target.symbol, target.type, span);
            st->expr = std::move(value);
            block->statements.push_back(std::move(st));
        }
    }
    return block;
}
// D1121: the statement form of the checked `if` expression `e`: an `if` / `if let`
// statement (a `match` statement for an `if let` pattern) whose arms run their statements
// and then assign or discard their value; an `else if` value nests the same way.
S Checker::if_statement(Expr& e, const ArmTarget& target) {
    std::erase(statement_forms, &e);
    auto st = make_stmt();
    st->span = e.span;
    auto& then = *e.arms[0];
    auto& otherwise = *e.arms[1];
    if (e.text == "if") {
        st->kind = Stmt::If;
        st->condition = std::move(e.args[0]);
        st->body = arm_block(then, target);
        st->otherwise = arm_block(otherwise, target);
        return st;
    }
    if (if_let_name(e)) {
        st->kind = Stmt::IfLet;
        st->name = then.bindings[0];
        st->symbol = then.symbols[0];
        st->type = then.types[0];
        st->condition = std::move(e.args[0]);
        st->body = arm_block(then, target);
        st->otherwise = arm_block(otherwise, target);
        return st;
    }
    auto match = make_expr();
    match->kind = Expr::Match;
    match->span = e.span;
    match->type = Type{"void"};
    match->statement_match = true;
    match->args = std::move(e.args);
    for (auto& arm : e.arms) {
        arm->body = arm_block(*arm, target);
        arm->terminates = false;
    }
    match->arms = std::move(e.arms);
    st->kind = Stmt::Match;
    st->if_let_pattern = true;
    st->expr = std::move(match);
    return st;
}
// D1125: what the statement evaluates before a hoisted `if` must not observe its arms or
// be observed by them: constants, reads of immutable locals (not through a `&mut` or a raw
// pointer), member paths of those, and borrows of a local path (an address only).
bool Checker::inert_path(const Expr& e) {
    if (e.kind == Expr::Name) {
        return true;
    }
    return e.kind == Expr::Member && !e.args.empty() &&
           e.args[0]->type.form != Type::MutableReference && !e.args[0]->type.pointer() &&
           inert_path(*e.args[0]);
}
bool Checker::inert_operand(const Expr& e) {
    switch (e.kind) {
    case Expr::Integer:
    case Expr::Float:
    case Expr::Boolean:
    case Expr::Null:
        return true;
    case Expr::Name:
        return !e.is_place || !e.mutable_place;
    case Expr::Member:
        return inert_path(e) && inert_operand(*e.args[0]);
    case Expr::Borrow:
        return !e.args.empty() && inert_path(*e.args[0]);
    default:
        return static_cast<bool>(e.constant);
    }
}
// D1121: the block statement at `i` holds a statement-form `if` (registered past `mark`)
// as its whole value: `let x = if ..;` becomes `let x;` (no initializer: the lowering and
// the borrow check take it as moved out) then the `if` statement assigning x; `return if
// ..;` assigns a fresh `$if` local first; `discard if ..;` discards in each arm; `x = if
// ..;` assigns x. Returns the index of the last statement it made. Any other place stays
// E0901.
size_t Checker::if_statement_form(Stmt& block, size_t i, size_t mark) {
    Stmt& child = *block.statements[i];
    const auto registered = [&](const Expr* e) {
        return e && std::find(statement_forms.begin() + static_cast<std::ptrdiff_t>(mark),
                              statement_forms.end(), e) != statement_forms.end();
    };
    const auto at = [&](size_t k) {
        return block.statements.begin() + static_cast<std::ptrdiff_t>(k);
    };
    Expr* top = child.expr.get();
    if (registered(top)) {
        if (child.kind == Stmt::Binding && !child.destructure && !child.destructure_part) {
            const ArmTarget target{ArmTarget::Assign, child.name, child.symbol, child.type};
            auto form = if_statement(*child.expr, target);
            child.expr = nullptr;
            child.annotation = child.type;
            child.mutable_binding = true;
            block.statements.insert(at(i + 1), std::move(form));
            ++i;
        } else if (child.kind == Stmt::Return) {
            const Type type = top->type;
            const std::string name = "$if" + std::to_string(++if_form_locals);
            auto local = make_stmt();
            local->kind = Stmt::Binding;
            local->span = top->span;
            local->name = name;
            local->type = type;
            local->annotation = type;
            local->mutable_binding = true;
            local->symbol = symbols_.Bind(name, type, true, top->span);
            const ArmTarget target{ArmTarget::Assign, name, local->symbol, type};
            auto form = if_statement(*child.expr, target);
            E read = local_name(name, local->symbol, type, top->span);
            if (type.needs_cleanup() || !type.copyable()) {
                auto moved = make_expr();
                moved->kind = Expr::Move;
                moved->text = "move";
                moved->type = type;
                moved->span = read->span;
                moved->args.push_back(std::move(read));
                read = std::move(moved);
            }
            child.expr = std::move(read);
            block.statements.insert(at(i), std::move(form));
            block.statements.insert(at(i), std::move(local));
            i += 2;
        } else if (child.kind == Stmt::Discard || child.kind == Stmt::Expression) {
            const ArmTarget target{ArmTarget::Discard, "", -1, top->type};
            block.statements[i] = if_statement(*child.expr, target);
        } else if (child.kind == Stmt::Assign && child.op == "=" && child.place &&
                   child.place->kind == Expr::Name && child.place->symbol >= 0 &&
                   child.place->link_name.empty()) {
            const ArmTarget target{ArmTarget::Assign, child.place->text, child.place->symbol,
                                   child.place->type};
            block.statements[i] = if_statement(*child.expr, target);
        }
    }
    if (statement_forms.size() > mark) {
        i = hoist_statement_forms(block, i, registered);
        if (aborted()) {
            return i;
        }
    }
    if (statement_forms.size() > mark) {
        fail_nonthrowing(
            s, "E0901",
            "an `if` expression with nested control flow, `break` / `continue` or `if "
            "let name = ..` in an arm runs before its statement, so the statement may "
            "evaluate only constants and immutable locals before it, and not in a `match` "
            "arm or after `&&` / `||` / `??`; bind it with `let` first",
            statement_forms.back()->span);
        return i;
    }
    return i;
}
void Checker::check_match(Expr& e, std::optional<Type> expected, bool statement_context) {
    if (e.text == "if") {
        check_if_expression(e, std::move(expected));
        return;
    }
    if (if_let_name(e)) {
        check_if_let_name(e, std::move(expected));
        return;
    }
    e.statement_match = statement_context;
    expression(e.args[0]);
    if (aborted()) {
        return;
    }
    const bool borrowed = e.args[0]->type.reference();
    const auto& type = borrowed ? *e.args[0]->type.element : e.args[0]->type;
    if (std::ranges::any_of(e.arms,
                            [](const auto& a) { return a && !a->alternatives.empty(); })) {
        std::vector<AstPtr<MatchArm>> expanded;
        expanded.reserve(e.arms.size() * 2);
        uint32_t next_or_group = 1;
        for (auto& arm : e.arms) {
            if (!arm || arm->alternatives.empty()) {
                expanded.push_back(std::move(arm));
                continue;
            }
            const uint32_t gid = next_or_group++;
            auto alts = std::move(arm->alternatives);
            arm->alternatives.clear();
            arm->or_group = gid;
            std::vector<AstPtr<MatchArm>> cloned_alts;
            cloned_alts.reserve(alts.size());
            for (const auto& alt : alts) {
                auto copy = make_match_arm();
                copy->span = alt.span;
                copy->variant = alt.variant;
                copy->fields = alt.fields;
                copy->bindings = alt.bindings;
                copy->payload_patterns = alt.payload_patterns;
                copy->positional = alt.positional;
                copy->or_group = gid;
                copy->target_conditions = arm->target_conditions;
                if (arm->guard) {
                    copy->guard = clone_ast_expr(*arm->guard);
                }
                if (arm->expr) {
                    copy->expr = clone_ast_expr(*arm->expr);
                }
                if (arm->body) {
                    copy->body = clone_ast_stmt(*arm->body);
                }
                cloned_alts.push_back(std::move(copy));
            }
            expanded.push_back(std::move(arm));
            for (auto& copy : cloned_alts) {
                expanded.push_back(std::move(copy));
            }
        }
        e.arms = std::move(expanded);
    }
    if (type.integer() || type.character()) {
        check_value_match(e, type, std::move(expected), statement_context);
        return;
    }
    const auto* d = DistinctStructure(program, type);
    if (d && d->c_enum) {
        // R6a.7 slice 3 (spec 14): an open c enum matches its raw value; `.name` arms are
        // its constants, and `_` is required even when every constant is listed (E0604).
        const bool fallback = std::ranges::any_of(
            e.arms, [](const auto& arm) { return arm->wildcard && !arm->guard; });
        if (!fallback) {
            fail_nonthrowing(
                s, "E0604",
                "a match on c enum '" + d->name + "' needs a `_` arm: any " +
                    display_type(d->fields[0].type) + " value is a valid '" + d->name + "'",
                e.span);
            return;
        }
        const Type repr = d->fields[0].type;
        const Type enum_type = type; // `type` views e.args[0], rewrapped below
        dereference(e.args[0]);
        if (aborted()) {
            return;
        }
        auto wrapped = make_expr();
        wrapped->kind = Expr::PointerMethod;
        wrapped->text = "distinct_repr";
        wrapped->span = e.args[0]->span;
        wrapped->type = repr;
        wrapped->args.push_back(std::move(e.args[0]));
        e.args[0] = std::move(wrapped);
        for (auto& arm : e.arms) {
            if (arm->variant.empty()) {
                continue;
            }
            const auto [_, member] = c_enum_member(arm->variant, enum_type);
            if (!member || !arm->fields.empty()) {
                fail_nonthrowing(s, "E0100",
                                 "c enum '" + d->name + "' has no constant '" +
                                     arm->variant.substr(1) + "'",
                                 arm->span);
                return;
            }
            MatchArm::ValuePattern pattern;
            pattern.span = arm->span;
            pattern.low = c_enum_literal(*member, arm->span);
            arm->values.push_back(std::move(pattern));
            arm->variant.clear();
        }
        check_value_match(e, repr, std::move(expected), statement_context);
        return;
    }
    if (TupleStructure(program, type) ||
        (type.form == Type::Named && (!type.traits || !type.traits->enumeration) &&
         (!d || !d->c_enum) && program.structures && program.structures->contains(type.name))) {
        check_struct_match(e, type, borrowed, std::move(expected), statement_context);
        return;
    }
    if (type.form == Type::Optional) {
        // RF2.d.6 (D1100): `if let _ = opt` is the match `{ _ => A, _ => B }` (spec 7,
        // D-C221): `_` matches always, so it never tests presence. Say what does.
        const bool if_let_wildcard =
            e.arms.size() == 2 && e.arms[0]->wildcard && e.arms[1]->wildcard;
        fail_nonthrowing(
            s, "E0102",
            if_let_wildcard
                ? "`if let _` / `while let _` on an optional never tests presence (`_` is the "
                  "catch-all pattern); write `if (value != null) { .. }`, or bind the "
                  "payload with `if let x = value { .. }`"
                : "match requires a tagged enum scrutinee; unwrap an optional with `if "
                  "let x = value { .. } else { .. }` or `value ?? fallback`",
            e.span);
        return;
    }
    if (!type.traits || !type.traits->enumeration) {
        fail_nonthrowing(s, "E0102", "match requires a tagged enum, tuple, or struct scrutinee",
                         e.span);
        return;
    }
    const auto& enumeration = *program.enumerations->at(type.name);
    std::set<size_t> covered;
    const exhaustive::Space space(program);
    std::vector<exhaustive::Row> rows; // unguarded arms, for E0310
    bool wildcard = false;
    bool all_return = true;
    std::optional<Type> common = std::move(expected);
    std::unordered_map<uint32_t, std::map<std::string, Type>> or_group_bindings;
    for (auto& arm : e.arms) {
        if (wildcard) {
            fail_nonthrowing(s, "E0311", "a match arm after the catch-all is unreachable",
                             arm->span);
            return;
        }
        scopes.Push();
        struct ScopePop {
            decltype(scopes)& s;
            ~ScopePop() { s.Pop(); }
        } arm_scope{scopes};
        // A borrowed scrutinee leaves nested results with their owner (R4a.7, D148): an
        // ignored or omitted payload discards nothing.
        if (arm->wildcard) {
            for (size_t v = 0; v < enumeration.variants.size() && !borrowed; ++v) {
                if (!covered.contains(v)) {
                    for (const auto& field : enumeration.variants[v].fields) {
                        if (field.type.contains_result()) {
                            fail_nonthrowing(
                                s, "E0301",
                                "a catch-all cannot silently discard a nested result; bind "
                                "and handle it or explicitly discard the scrutinee",
                                arm->span);
                            return;
                        } else if (field.type.contains_linear()) {
                            FailUnconsumed(program, s, field.type,
                                            "a catch-all cannot drop a linear payload; bind it",
                                            arm->span);
                            return;
                        }
                    }
                }
            }
            wildcard = !arm->guard;
            if (wildcard) {
                rows.push_back({exhaustive::Pat{}});
            }
        } else {
            if (!arm->values.empty() || arm->is_struct_pattern) {
                fail_nonthrowing(s, "E0102",
                                 "expected enum variant pattern for '" + display_type(type) + "'",
                                 arm->span);
                return;
            }
            // D486: a variant arm of an owned match takes the value apart (payload moved
            // out or dropped field by field), which would skip the enum's destructor.
            if (!borrowed && enumeration.has_destructor()) {
                fail_nonthrowing(
                    s, "E0206",
                    "cannot match '" + enumeration.name +
                        "' by value: it has a custom destructor (match a borrow instead)",
                    arm->span);
                return;
            }
            if ((type.form == Type::Result) != arm->positional) {
                fail_nonthrowing(
                    s, "E0102",
                    "result patterns use ok(...) / err(...); enum patterns use .variant",
                    arm->span);
                return;
            }
            auto variant = variant_named(arm->variant, arm->span, type);
            if (aborted() || !variant) {
                return;
            }
            arm->variant_index = variant->second;
            WarnVariantDeprecated(program, unit, s, enumeration, arm->variant_index, arm->span);
            CheckVariantGate(s,*arm, enumeration.variants[arm->variant_index]);
            if (aborted()) {
                return;
            }
            links_.IndexVariant(arm->variant, arm->span, enumeration, arm->variant_index);
            if (type.form == Type::Result &&
                arm->fields.size() != enumeration.variants[arm->variant_index].fields.size()) {
                fail_nonthrowing(s, "E0102",
                                 "result pattern payload count does not match its variant",
                                 arm->span);
                return;
            }
            const bool has_subpatterns = !arm->payload_patterns.empty();
            exhaustive::Pat arm_pattern{
                exhaustive::Pat::Kind::kCtor, arm->variant_index, {}, {}};
            arm_pattern.subs.resize(enumeration.variants[arm->variant_index].fields.size());
            if (has_subpatterns) {
                arm->field_paths.clear();
                arm->field_tests.clear();
                arm->drop_paths.clear();
                arm->symbols.clear();
                arm->types.clear();
                std::set<size_t> fields;
                bool refutable = false;
                std::vector<std::string> leaf_bindings;
                for (size_t i = 0; i < arm->fields.size(); ++i) {
                    auto [field, index] = variant_field(enumeration, arm->variant_index,
                                                        arm->fields[i], arm->span);
                    if (aborted() || !field) {
                        return;
                    }
                    if (!fields.insert(index).second) {
                        fail_nonthrowing(s, "E0101", "duplicate payload field in match pattern",
                                         arm->span);
                        return;
                    }
                    arm->field_indices.push_back(index);
                    check_match_subpattern(*arm, *arm->payload_patterns[i], field->type,
                                           borrowed, e.args[0]->type.form, {index}, refutable,
                                           leaf_bindings);
                    if (aborted()) {
                        return;
                    }
                    arm_pattern.subs[index] =
                        space.Lower(*arm->payload_patterns[i], field->type);
                }
                arm->bindings = std::move(leaf_bindings);
                const auto& payload = enumeration.variants[arm->variant_index].fields;
                for (size_t i = 0; i < payload.size(); ++i) {
                    if (!borrowed && !fields.contains(i)) {
                        if (payload[i].type.contains_result()) {
                            fail_nonthrowing(
                                s, "E0301",
                                "a result-bearing payload field cannot be omitted from a "
                                "match pattern",
                                arm->span);
                            return;
                        } else if (payload[i].type.contains_linear()) {
                            FailUnconsumed(program, s, payload[i].type,
                                            "a linear payload field cannot be omitted from a "
                                            "match pattern",
                                            arm->span);
                            return;
                        } else if (MayNeedDrop(payload[i].type)) {
                            arm->drop_paths.push_back({{i}, payload[i].type});
                        }
                    }
                }
                if (arm->guard || refutable ? covered.contains(arm->variant_index)
                                            : !covered.insert(arm->variant_index).second) {
                    fail_nonthrowing(s, "E0311", "duplicate enum match arm", arm->span);
                    return;
                }
            } else {
                // D649: a guarded arm covers nothing; after an unguarded arm of its variant it
                // is unreachable.
                if (arm->guard ? covered.contains(arm->variant_index)
                               : !covered.insert(arm->variant_index).second) {
                    fail_nonthrowing(s, "E0311", "duplicate enum match arm", arm->span);
                    return;
                }
                std::set<size_t> fields;
                for (size_t i = 0; i < arm->fields.size(); ++i) {
                    auto [field, index] = variant_field(enumeration, arm->variant_index,
                                                        arm->fields[i], arm->span);
                    if (aborted() || !field) {
                        return;
                    }
                    if (!fields.insert(index).second) {
                        fail_nonthrowing(s, "E0101", "duplicate payload field in match pattern",
                                         arm->span);
                        return;
                    }
                    arm->field_indices.push_back(index);
                    auto binding_type = borrowed
                                            ? Type::compose(e.args[0]->type.form, field->type)
                                            : field->type;
                    arm->types.push_back(binding_type);
                    ChargeValueResults(program, s, binding_type, arm->span);
                    if (aborted()) {
                        return;
                    }
                    arm->symbols.push_back(
                        arm->bindings[i] == "_"
                            ? -1
                            : symbols_.Bind(arm->bindings[i], binding_type, false, arm->span));
                    if (!borrowed && arm->bindings[i] == "_" && field->type.contains_result()) {
                        fail_nonthrowing(
                            s, "E0301",
                            "a nested result payload must be bound and handled or explicitly "
                            "discarded",
                            arm->span);
                        return;
                    } else if (!borrowed && arm->bindings[i] == "_" &&
                               field->type.contains_linear()) {
                        FailUnconsumed(program, s, field->type, "a linear payload cannot be bound to `_`",
                                        arm->span);
                        return;
                    }
                }
                const auto& payload = enumeration.variants[arm->variant_index].fields;
                for (size_t i = 0; i < payload.size(); ++i) {
                    if (!borrowed && !fields.contains(i) && payload[i].type.contains_result()) {
                        fail_nonthrowing(
                            s, "E0301",
                            "a result-bearing payload field cannot be omitted from a match "
                            "pattern",
                            arm->span);
                        return;
                    } else if (!borrowed && !fields.contains(i) &&
                               payload[i].type.contains_linear()) {
                        FailUnconsumed(program, s, payload[i].type,
                                        "a linear payload field cannot be omitted from a match "
                                        "pattern",
                                        arm->span);
                        return;
                    }
                }
            }
            if (!arm->guard) {
                rows.push_back({std::move(arm_pattern)});
            }
            if (arm->or_group != 0) {
                std::map<std::string, Type> cur_bindings;
                for (size_t i = 0; i < arm->bindings.size() && i < arm->symbols.size() &&
                                   i < arm->types.size();
                     ++i) {
                    if (arm->symbols[i] >= 0 && arm->bindings[i] != "_") {
                        cur_bindings.emplace(arm->bindings[i], arm->types[i]);
                    }
                }
                auto [git, inserted] = or_group_bindings.emplace(arm->or_group, cur_bindings);
                if (!inserted) {
                    if (git->second.size() != cur_bindings.size()) {
                        fail_nonthrowing(s, "E0102",
                                         "alternative patterns in `|` must bind the same names",
                                         arm->span);
                        return;
                    }
                    for (const auto& [bname, bty] : cur_bindings) {
                        const auto fit = git->second.find(bname);
                        if (fit == git->second.end()) {
                            fail_nonthrowing(
                                s, "E0102",
                                "alternative patterns in `|` bind mismatched name '" + bname + "'",
                                arm->span);
                            return;
                        }
                        if (fit->second != bty) {
                            fail_nonthrowing(s, "E0102",
                                             "alternative patterns in `|` bind '" + bname +
                                                 "' with mismatched types (`" +
                                                 display_type(fit->second) + "` vs `" +
                                                 display_type(bty) + "`)",
                                             arm->span);
                            return;
                        }
                    }
                }
            }
        }
        match_guard(*arm);
        if (aborted()) {
            return;
        }
        match_arm_body(*arm, common, statement_context, all_return, e.text == "if let");
        if (aborted()) {
            return;
        }
    }
    // H5.4b: exhaustive per configuration: inactive variants need no arm. Payload
    // sub-patterns cover a variant together (`.f { on: true }` + `.f { on: false }`).
    if (!wildcard) {
        if (const auto witness = space.Missing(rows, std::span(&type, 1))) {
            fail_nonthrowing(
                s, "E0310",
                "enum match must cover every variant or include a catch-all (missing `" +
                    witness->front() + "`)",
                e.span);
            return;
        }
    }
    e.type = common.value_or(Type{"void"});
    e.terminates = all_return;
}
// L8 (D649): the guard runs with the arm's bindings in scope and must not move anything
// (a failed guard re-dispatches to later arms, which still see the scrutinee whole).
const Expr* Checker::guard_move(const Expr& e) {
    if (e.kind == Expr::Move) {
        return &e;
    }
    for (const auto& arg : e.args) {
        if (const Expr* found = arg ? guard_move(*arg) : nullptr) {
            return found;
        }
    }
    return nullptr;
}
void Checker::match_guard(MatchArm& arm) {
    if (!arm.guard) {
        return;
    }
    expression(arm.guard, Type{"bool"});
    if (aborted()) {
        return;
    }
    if (arm.guard->type != Type{"bool"}) {
        fail_nonthrowing(s, "E0102",
                         "a match guard must be 'bool', found '" + display_type(arm.guard->type) +
                             "'",
                         arm.guard->span);
        return;
    }
    if (const Expr* moved = guard_move(*arm.guard)) {
        fail_nonthrowing(s, "E0313",
                         "a match guard cannot move a value; borrow it or test a copy instead",
                         moved->span);
        return;
    }
}
// RF2.d.2 (P-011, D1068): a block yields no value (no implicit tail, explicit `return`), so
// a block arm of a value-producing match must leave: it ends in `return` or a `never` call
// (panic) on its one straight-line path. `break` / `continue` and nested control flow in
// such an arm stay E0901 for now (the borrow checker walks the arm inside the expression).
// D1107: an `if` expression arm `{ statements.. value }` (arm.expr after arm.body) takes the
// same straight-line statements, and none may leave (the value would be unreachable).
// D1121: an `if` expression arm may hold any statements: nested control flow, `break` /
// `continue`, or `return` after it. Such an `if` takes its statement form once checked
// (if_statement_form), so lowering and the borrow check see an `if` statement assigning
// the value; `if_statement_form_needed` (member, beside allow_meta_receiver) tells
// check_if_expression to register it.
void Checker::value_match_block_arm(MatchArm& arm, bool if_arm) {
    const Stmt& body = *arm.body;
    bool straight = body.kind == Stmt::Block;
    bool loop_exit = false;
    if (straight) {
        for (const auto& st : body.statements) {
            if (!st) {
                continue;
            }
            switch (st->kind) {
            case Stmt::Binding:
            case Stmt::Assign:
            case Stmt::Expression:
            case Stmt::Discard:
            case Stmt::Return:
                break;
            case Stmt::Break:
            case Stmt::Continue:
                loop_exit = true;
                straight = false;
                break;
            default:
                straight = false;
                break;
            }
        }
    }
    if (arm.expr) { // D1107: statements before an `if` arm's value
        if (arm.terminates || loop_exit) {
            fail_nonthrowing(
                s, "E0102",
                "this `if` expression arm always leaves (`return` / `break` / a panic) "
                "before its value, so the value is never reached; remove the value or "
                "the leaving statement",
                arm.span);
            return;
        }
        if_statement_form_needed = if_statement_form_needed || !straight;
        return;
    }
    if (arm.terminates && straight) {
        return;
    }
    if (if_arm) {
        if (!arm.terminates && !loop_exit) {
            fail_nonthrowing(
                s, "E0102",
                "an `if` expression arm must end in its value (an expression without "
                "`;`: `{ a }`) or leave with `return`, `break` or a panic",
                arm.span);
            return;
        }
        // D1121: it leaves after nested control flow, or with `break` / `continue`.
        arm.terminates = true;
        if_statement_form_needed = true;
        return;
    }
    if (!arm.terminates && !loop_exit) {
        fail_nonthrowing(
            s, "E0102",
            if_arm ? "an `if` expression arm must end in its value (an expression without "
                     "`;`: `{ a }`) or leave with `return` or a panic"
                   : "a block arm of a value-producing match must leave with `return` or "
                     "a panic (blocks yield no value); give the value as an expression "
                     "arm `pattern => value,`",
            arm.span);
        return;
    }
    fail_nonthrowing(
        s, "E0901",
        std::string(if_arm ? "an `if` expression arm"
                           : "a block arm of a value-producing "
                             "match") +
            " supports only straight-line statements ending in `return` or a panic for "
            "now (`break` / `continue` / nested control flow: use " +
            (if_arm ? "an `if`" : "a match") + " statement)",
        arm.span);
    return;
}
// D1107: an expression arm (or an `if` arm's value) that calls a `never` fn (a panic,
// `process::exit`) leaves: it joins any arm type, like a leaving block arm. Such a call's
// natural type is void (Function::never_result), so a void call is checked without the
// arms' expected type and leaves when the checked call terminates.
bool Checker::void_call_value(const E& value) {
    if (value->kind != Expr::Call && value->kind != Expr::MethodCall) {
        return false;
    }
    const auto natural = hint(value);
    if (aborted()) {
        return false;
    }
    return natural && *natural == Type{"void"};
}
void Checker::match_arm_body(MatchArm& arm, std::optional<Type>& common, bool statement_context,
                    bool& all_return, bool if_arm) {
    Type arm_type;
    if (arm.body) {
        arm.terminates = statement(*arm.body, false);
        if (aborted()) {
            return;
        }
        if (!statement_context) {
            value_match_block_arm(arm, if_arm);
            if (aborted()) {
                return;
            }
        }
    }
    if (arm.expr) {
        const bool is_void_call = !statement_context && void_call_value(arm.expr);
        if (aborted()) {
            return;
        }
        if (is_void_call) {
            expression(arm.expr);
            if (aborted()) {
                return;
            }
            arm.terminates = arm.expr->terminates;
            arm_type = arm.expr->type;
        } else {
            expression(arm.expr, common);
            if (aborted()) {
                return;
            }
            arm_type = arm.expr->type;
        }
    }
    if (!arm.terminates) {
        if (!common) {
            common = arm_type;
        } else if (*common != arm_type) {
            fail_nonthrowing(
                s, "E0102",
                if_arm ? "`if` expression arms must have a common type: found '" +
                             display_type(*common) + "' and '" + display_type(arm_type) + "'"
                       : "match arms must have a common result type",
                arm.span);
            return;
        }
    }
    all_return = all_return && arm.terminates;
}
// Integer / char match (R2.2, D539-D543): literal, inclusive-range and or-patterns. Patterns
// never overlap (E0311), so lowering may test them in any order; without `_` the patterns
// must cover the whole domain (E0310).
void Checker::check_value_match(Expr& e, const Type& type, std::optional<Type> expected,
                       bool statement_context) {
    if (e.args[0]->type.reference()) {
        fail_nonthrowing(s, "E0102",
                         "integer and char matches take a value; dereference the scrutinee",
                         e.args[0]->span);
        return;
    }
    MatchIntervals matches;
    bool wildcard = false;
    bool all_return = true;
    std::optional<Type> common = std::move(expected);
    size_t arm_index = 0;
    for (auto& arm : e.arms) {
        ++arm_index;
        if (wildcard) {
            fail_nonthrowing(s, "E0311", "a match arm after the catch-all is unreachable",
                             arm->span);
            return;
        }
        if (arm->wildcard) {
            wildcard = !arm->guard;
        } else if (arm->values.empty()) {
            fail_nonthrowing(s, "E0102",
                             "a " + display_type(type) +
                                 " match takes literal, `a..=b` range or `_` patterns",
                             arm->span);
            return;
        }
        for (auto& pattern : arm->values) {
            auto bound = [&](E& value) -> Wide {
                expression(value, type);
                if (aborted()) {
                    return Wide{0};
                }
                const Wide c = PatternConstant(program, s, type, *value);
                if (aborted()) {
                    return Wide{0};
                }
                return c;
            };
            const Wide low = bound(pattern.low);
            if (aborted()) {
                return;
            }
            const Wide high = pattern.high ? bound(pattern.high) : low;
            if (aborted()) {
                return;
            }
            matches.Add(s, pattern, low, high, arm_index, arm->guard != nullptr);
            if (aborted()) {
                return;
            }
        }
        scopes.Push();
        struct ScopePop {
            decltype(scopes)& s;
            ~ScopePop() { s.Pop(); }
        } arm_scope{scopes};
        match_guard(*arm);
        if (aborted()) {
            return;
        }
        match_arm_body(*arm, common, statement_context, all_return, e.text == "if let");
        if (aborted()) {
            return;
        }
    }
    matches.Check(program, s, type, wildcard, e.span);
    if (aborted()) {
        return;
    }
    e.type = common.value_or(Type{"void"});
    e.terminates = all_return;
}

}  // namespace crux
