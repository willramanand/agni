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

namespace Agni {

void Checker::check_match_subpattern(MatchArm& arm, MatchPattern& pat, const Type& expected_type,
                            bool borrowed, Type::Form ref_form, const std::vector<size_t>& path,
                            bool& refutable, std::vector<std::string>& out_bindings) {
    switch (pat.m_Kind) {
    case MatchPattern::Kind::Wildcard:
        if (!borrowed) {
            if (expected_type.ContainsLinear()) {
                FailUnconsumed(program, s, expected_type, "a linear value cannot be bound to `_`",
                                pat.m_Span);
                return;
            }
            if (expected_type.ContainsResult()) {
                fail_nonthrowing(
                    s, "E0301",
                    "a nested result must be bound and handled or explicitly discarded", pat.m_Span);
                return;
            }
            if (MayNeedDrop(expected_type)) {
                arm.m_DropPaths.emplace_back(path, expected_type);
            }
        }
        return;
    case MatchPattern::Kind::Binding: {
        const Type binding_type =
            borrowed ? Type::Compose(ref_form, expected_type) : expected_type;
        ChargeValueResults(program, s, binding_type, pat.m_Span);
        if (aborted()) {
            return;
        }
        out_bindings.push_back(pat.m_Name);
        arm.m_FieldPaths.push_back(path);
        arm.m_Types.push_back(binding_type);
        arm.m_Symbols.push_back(symbols_.Bind(pat.m_Name, binding_type, false, pat.m_Span));
        return;
    }
    case MatchPattern::Kind::Bool:
        if (expected_type != Type{"bool"}) {
            fail_nonthrowing(
                s, "E0102",
                "boolean pattern cannot match a '" + display_type(expected_type) + "' value",
                pat.m_Span);
            return;
        }
        refutable = true;
        arm.m_FieldTests.push_back({path, {}, expected_type, true, pat.m_BoolVal, pat.m_Span});
        return;
    case MatchPattern::Kind::Value: {
        refutable = true;
        auto ranges = validate_subpattern_values(expected_type, pat.m_Values);
        if (aborted()) {
            return;
        }
        arm.m_FieldTests.push_back(
            {path, std::move(ranges), expected_type, false, false, pat.m_Span});
        return;
    }
    case MatchPattern::Kind::Tuple: {
        const Structure* tup = TupleStructure(program, expected_type);
        if (!tup) {
            fail_nonthrowing(
                s, "E0102",
                "tuple pattern requires a tuple value, found " + display_type(expected_type),
                pat.m_Span);
            return;
        }
        const bool arity_ok =
            pat.m_Rest ? (tup->m_Fields.size() >= pat.m_Arity) : (tup->m_Fields.size() == pat.m_Arity);
        if (!arity_ok) {
            fail_nonthrowing(s, "E0102",
                             "tuple pattern has " + std::to_string(pat.m_Arity) +
                                 (pat.m_Rest ? "+ elements" : " elements") + ", but the tuple has " +
                                 std::to_string(tup->m_Fields.size()),
                             pat.m_Span);
            return;
        }
        std::vector<bool> listed(tup->m_Fields.size(), false);
        for (const auto& entry : pat.m_Entries) {
            const size_t idx = std::stoul(entry.m_Key);
            listed[idx] = true;
            auto next_path = path;
            next_path.push_back(idx);
            check_match_subpattern(arm, *entry.m_Sub, tup->m_Fields[idx].m_Type, borrowed, ref_form,
                                   next_path, refutable, out_bindings);
            if (aborted()) {
                return;
            }
        }
        for (size_t i = 0; i < tup->m_Fields.size() && !borrowed; ++i) {
            if (listed[i]) {
                continue;
            }
            const auto& f = tup->m_Fields[i];
            if (f.m_Type.ContainsLinear()) {
                FailUnconsumed(program, s, f.m_Type, "`..` cannot drop a linear tuple element; bind it",
                                pat.m_Span);
                return;
            }
            if (f.m_Type.ContainsResult()) {
                fail_nonthrowing(s, "E0301",
                                 "`..` cannot drop a tuple element holding a result; bind it",
                                 pat.m_Span);
                return;
            }
            if (MayNeedDrop(f.m_Type)) {
                auto drop_path = path;
                drop_path.push_back(i);
                arm.m_DropPaths.emplace_back(std::move(drop_path), f.m_Type);
            }
        }
        return;
    }
    case MatchPattern::Kind::Struct: {
        const auto found = expected_type.m_Form == Type::Form::Named && expected_type.m_Traits &&
                                   !expected_type.m_Traits->m_Enumeration
                               ? program.m_Structures->find(expected_type.m_Name)
                               : program.m_Structures->end();
        if (found == program.m_Structures->end() || found->second->m_Tuple) {
            fail_nonthrowing(
                s, "E0102",
                "struct pattern requires a struct value, found " + display_type(expected_type),
                pat.m_Span);
            return;
        }
        const Structure& structure = *found->second;
        if (pat.m_StructType) {
            const Structure& base = structure.m_InstanceOf ? *structure.m_InstanceOf : structure;
            if (const auto info = FindDeprecation(base.m_Annotations)) {
                EmitDeprecationWarning(program, unit, s, pat.m_Span, base.m_Name, *info, &base);
            }
        }
        if (pat.m_StructType) {
            std::string_view written = pat.m_StructType->m_Name.Str();
            if (const auto cut = written.find_last_of(":."); cut != std::string_view::npos) {
                written.remove_prefix(cut + 1);
            }
            bool same = written == structure.m_Name;
            if (same && pat.m_StructType->m_Args) {
                const Type resolved =
                    ResolveLocalType(program, unit, scopes, *pat.m_StructType, pat.m_Span);
                if (aborted()) {
                    return;
                }
                same = resolved.m_Name == expected_type.m_Name;
            }
            if (!same) {
                fail_nonthrowing(s, "E0102",
                                 "this pattern matches '" + pat.m_StructType->m_Name.Str() +
                                     "', but the value is " + display_type(expected_type),
                                 pat.m_Span);
                return;
            }
        }
        const bool foreign = structure.m_ModuleName != module.m_Name;
        if (!borrowed && foreign && (structure.m_Linear || expected_type.m_Traits->m_LinearRoot)) {
            FailForeignDestructure(program, s,
                expected_type,
                "a linear struct can be destructured only in its defining module", pat.m_Span);
            return;
        }
        if (!borrowed && foreign && structure.HasDestructor()) {
            fail_nonthrowing(s, "E0206",
                             "destructuring '" + structure.m_Name +
                                 "' would skip its destructor; only its defining module may",
                             pat.m_Span);
            return;
        }
        std::vector<bool> listed(structure.m_Fields.size(), false);
        for (const auto& entry : pat.m_Entries) {
            const auto it = std::ranges::find_if(
                structure.m_Fields, [&](const Field& f) { return f.m_Name == entry.m_Key; });
            if (it == structure.m_Fields.end()) {
                fail_nonthrowing(s, "E0102",
                                 "struct '" + structure.m_Name + "' has no field '" + entry.m_Key +
                                     '\'',
                                 entry.m_Span);
                return;
            }
            const size_t idx = static_cast<size_t>(it - structure.m_Fields.begin());
            if (foreign && (!it->m_PublicSymbol ||
                            PackageHidden(program, unit, *it, structure.m_ModuleName))) {
                fail_nonthrowing(s, "E0111",
                                 "field '" + entry.m_Key + "' is private to module " +
                                     structure.m_ModuleName,
                                 entry.m_Span);
                return;
            }
            if (listed[idx]) {
                fail_nonthrowing(s, "E0102", "field '" + entry.m_Key + "' is listed twice",
                                 entry.m_Span);
                return;
            }
            WarnFieldDeprecated(program, unit, s, structure, idx, entry.m_Span);
            if (entry.m_Sub->m_Kind != MatchPattern::Kind::Binding ||
                entry.m_Sub->m_Name != entry.m_Key) {
                if (const auto* owner = FindUnitByModule(program, structure.m_ModuleName)) {
                    IndexLink(program, s, entry.m_Span, Describe(*owner, structure, *it));
                }
            }
            listed[idx] = true;
            auto next_path = path;
            next_path.push_back(idx);
            check_match_subpattern(arm, *entry.m_Sub, it->m_Type, borrowed, ref_form, next_path,
                                   refutable, out_bindings);
            if (aborted()) {
                return;
            }
        }
        for (size_t i = 0; i < structure.m_Fields.size(); ++i) {
            if (listed[i]) {
                continue;
            }
            const auto& f = structure.m_Fields[i];
            if (!pat.m_Rest) {
                fail_nonthrowing(s, "E0102",
                                 "the pattern does not list field '" + f.m_Name + "' of '" +
                                     structure.m_Name + "'; bind it or end with `..`",
                                 pat.m_Span);
                return;
            }
            if (!borrowed && f.m_Type.ContainsLinear()) {
                FailUnconsumed(program, s, f.m_Type, "`..` cannot drop the linear field; bind it", pat.m_Span);
                return;
            }
            if (!borrowed && f.m_Type.ContainsResult()) {
                fail_nonthrowing(s, "E0301",
                                 "`..` cannot drop a field holding a result; bind it", pat.m_Span);
                return;
            }
            if (!borrowed && MayNeedDrop(f.m_Type)) {
                auto drop_path = path;
                drop_path.push_back(i);
                arm.m_DropPaths.emplace_back(std::move(drop_path), f.m_Type);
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
    const bool positional = pat.m_Name.front() != '.';
    const std::string written = positional ? '.' + pat.m_Name : pat.m_Name;
    refutable = true;
    if (const auto* d = DistinctStructure(program, expected_type); d && d->m_CEnum) {
        // An open c enum element matches its raw value (a `_` arm stays required: E0310).
        const auto [_, member] = c_enum_member(written, expected_type);
        if (!member || positional || !pat.m_Entries.empty()) {
            fail_nonthrowing(s, "E0100",
                             "c enum '" + d->m_Name + "' has no constant '" + written.substr(1) +
                                 "'",
                             pat.m_Span);
            return;
        }
        pat.m_Values.clear();
        MatchValuePattern value;
        value.m_Span = pat.m_Span;
        value.m_Low = c_enum_literal(*member, pat.m_Span);
        pat.m_Values.push_back(std::move(value));
        auto ranges = validate_subpattern_values(d->m_Fields[0].m_Type, pat.m_Values);
        if (aborted()) {
            return;
        }
        arm.m_FieldTests.push_back(
            {path, std::move(ranges), d->m_Fields[0].m_Type, false, false, pat.m_Span});
        return;
    }
    if (!expected_type.m_Traits || !expected_type.m_Traits->m_Enumeration ||
        expected_type.m_Form == Type::Form::Optional) {
        fail_nonthrowing(s, "E0102",
                         "variant pattern '" + written.substr(1) +
                             "' requires an enum value, found " + display_type(expected_type),
                         pat.m_Span);
        return;
    }
    if ((expected_type.m_Form == Type::Form::Result) != positional) {
        fail_nonthrowing(s, "E0102",
                         "result patterns use ok(...) / err(...); enum patterns use .variant",
                         pat.m_Span);
        return;
    }
    const auto variant = variant_named(written, pat.m_Span, expected_type);
    if (aborted() || !variant) {
        return;
    }
    const Enumeration& enumeration = *variant->first;
    const size_t index = variant->second;
    WarnVariantDeprecated(program, unit, s, enumeration, index, pat.m_Span);
    links_.IndexVariant(written, pat.m_Span, enumeration, index);
    if (!borrowed && enumeration.HasDestructor()) {
        fail_nonthrowing(s, "E0206",
                         "cannot match '" + enumeration.m_Name +
                             "' by value: it has a custom destructor (match a borrow instead)",
                         pat.m_Span);
        return;
    }
    const auto& payload = enumeration.m_Variants[index].m_Fields;
    if (positional && pat.m_Entries.size() != payload.size()) {
        fail_nonthrowing(s, "E0102", "result pattern payload count does not match its variant",
                         pat.m_Span);
        return;
    }
    arm.m_FieldTests.push_back({path, {}, expected_type, false, false, pat.m_Span, true, index});
    std::vector<bool> listed(payload.size(), false);
    for (const auto& entry : pat.m_Entries) {
        const auto [field, at] = variant_field(enumeration, index, entry.m_Key, entry.m_Span);
        if (aborted() || !field) {
            return;
        }
        if (listed[at]) {
            fail_nonthrowing(s, "E0101", "duplicate payload field in match pattern", entry.m_Span);
            return;
        }
        listed[at] = true;
        auto next_path = path;
        next_path.push_back(MatchArm::k_MatchVariantStep | index);
        next_path.push_back(at);
        check_match_subpattern(arm, *entry.m_Sub, field->m_Type, borrowed, ref_form, next_path,
                               refutable, out_bindings);
        if (aborted()) {
            return;
        }
    }
    for (size_t i = 0; i < payload.size() && !borrowed; ++i) {
        if (listed[i]) {
            continue;
        }
        if (payload[i].m_Type.ContainsResult()) {
            fail_nonthrowing(
                s, "E0301",
                "a result-bearing payload field cannot be omitted from a match pattern", pat.m_Span);
            return;
        }
        if (payload[i].m_Type.ContainsLinear()) {
            FailUnconsumed(program, s, payload[i].m_Type,
                            "a linear payload field cannot be omitted from a match pattern",
                            pat.m_Span);
            return;
        }
        if (MayNeedDrop(payload[i].m_Type)) {
            auto drop_path = path;
            drop_path.push_back(MatchArm::k_MatchVariantStep | index);
            drop_path.push_back(i);
            arm.m_DropPaths.emplace_back(std::move(drop_path), payload[i].m_Type);
        }
    }
}
void Checker::check_struct_match(Expr& e, const Type& type, bool borrowed, std::optional<Type> expected,
                        bool statement_context) {
    bool covered = false; // an irrefutable arm seen: later arms are unreachable (E0311)
    bool all_return = true;
    std::optional<Type> common = std::move(expected);
    const Type::Form ref_form = e.m_Args[0]->m_Type.m_Form;
    const exhaustive::Space space(program);
    std::vector<exhaustive::Row> rows; // unguarded arms, for E0310
    for (auto& arm : e.m_Arms) {
        if (covered) {
            fail_nonthrowing(s, "E0311", "a match arm after an exhaustive pattern is unreachable",
                             arm->m_Span);
            return;
        }
        scopes.Push();
        struct ScopePop {
            decltype(scopes)& s;
            ~ScopePop() { s.Pop(); }
        } arm_scope{scopes};
        arm->m_FieldPaths.clear();
        arm->m_FieldTests.clear();
        arm->m_DropPaths.clear();
        arm->m_Symbols.clear();
        arm->m_Types.clear();
        if (arm->m_Wildcard) {
            if (!borrowed) {
                if (type.ContainsResult()) {
                    fail_nonthrowing(
                        s, "E0301",
                        "a catch-all cannot silently discard a result; bind and handle it",
                        arm->m_Span);
                    return;
                } else if (type.ContainsLinear()) {
                    FailUnconsumed(program, s, type, "a catch-all cannot drop a linear value; bind it",
                                    arm->m_Span);
                    return;
                }
            }
            if (!arm->m_Guard) {
                covered = true;
                rows.push_back({exhaustive::Pat{}});
            }
        } else if (arm->m_IsStructPattern && arm->m_Pattern) {
            bool refutable = false;
            std::vector<std::string> leaf_bindings;
            check_match_subpattern(*arm, *arm->m_Pattern, type, borrowed, ref_form, {}, refutable,
                                   leaf_bindings);
            if (aborted()) {
                return;
            }
            arm->m_Bindings = std::move(leaf_bindings);
            if (!arm->m_Guard) {
                covered = covered || !refutable;
                rows.push_back({space.Lower(*arm->m_Pattern, type)});
            }
        } else {
            fail_nonthrowing(s, "E0102",
                             "a " + display_type(type) +
                                 " match expects a tuple, struct, or `_` pattern",
                             arm->m_Span);
            return;
        }
        match_guard(*arm);
        if (aborted()) {
            return;
        }
        match_arm_body(*arm, common, statement_context, all_return, e.m_Text == "if let");
        if (aborted()) {
            return;
        }
    }
    if (!covered) {
        if (const auto witness = space.Missing(rows, std::span(&type, 1))) {
            fail_nonthrowing(s, "E0310",
                             "match on '" + display_type(type) + "' is not exhaustive (missing `" +
                                 witness->front() + "`); add the missing arm or a `_` arm",
                             e.m_Span);
            return;
        }
    }
    e.m_Type = common.value_or(Type{"void"});
    e.m_Terminates = all_return;
}
// D1107: `if c { a } else { b }` (parser if_expression, text "if") is a value match on the
// bool c: the then arm matches 1 (true), the else arm is the catch-all. Arms follow the value
// match rules (match_arm_body): one common type, `never` / leaving arms join any type.
void Checker::check_if_expression(Expr& e, std::optional<Type> expected) {
    e.m_StatementMatch = false;
    expression(e.m_Args[0], Type{"bool"});
    if (aborted()) {
        return;
    }
    if (e.m_Args[0]->m_Type != Type{"bool"}) {
        fail_nonthrowing(s, "E0102",
                         "an `if` condition must be 'bool', found '" +
                             display_type(e.m_Args[0]->m_Type) + "'",
                         e.m_Args[0]->m_Span);
        return;
    }
    auto& then = *e.m_Arms[0];
    then.m_Values.clear(); // a generic instance re-checks a clone that has it
    {
        MatchArm::ValuePattern truth;
        truth.m_Span = then.m_Span;
        truth.m_Low = make_expr();
        truth.m_Low->m_Kind = Expr::Kind::Integer;
        truth.m_Low->m_Text = "1";
        truth.m_Low->m_Span = then.m_Span;
        truth.m_Low->m_Type = Type{"bool"};
        truth.m_Low->m_Constant = Wide{1};
        then.m_Values.push_back(std::move(truth));
    }
    bool all_return = true;
    std::optional<Type> common = std::move(expected);
    const bool outer_form = std::exchange(if_statement_form_needed, false);
    const size_t forms = statement_forms.size();
    for (auto& arm : e.m_Arms) {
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
    const bool nested = std::ranges::any_of(e.m_Arms, [&](const auto& arm) {
        return arm->m_Expr &&
               ((if_form(*arm->m_Expr) && arm->m_Expr->m_Terminates) ||
                std::find(statement_forms.begin() + static_cast<std::ptrdiff_t>(forms),
                          statement_forms.end(), arm->m_Expr.Get()) != statement_forms.end());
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
            e.m_Span);
        return;
    }
    e.m_Type = common.value_or(Type{"void"});
    e.m_Terminates = all_return;
    if (form) {
        statement_forms.push_back(&e);
    }
}
// D1120: `if let name = optional { a } else { b }` (parser if_expression: text "if let",
// the then arm's one binding and no pattern) binds the payload like the `if let`
// statement (spec l.263: a borrowed scrutinee binds `&T` / `&mut T`). It always takes the
// statement form (`Stmt::Kind::IfLet` assigning the value).
bool Checker::if_let_name(const Expr& e) {
    if (e.m_Kind != Expr::Kind::Match || e.m_Text != "if let" || e.m_Arms.size() != 2) {
        return false;
    }
    const auto& then = *e.m_Arms[0];
    return then.m_Bindings.size() == 1 && !then.m_Pattern && !then.m_IsStructPattern &&
           then.m_Variant.empty() && then.m_Values.empty() && !then.m_Wildcard;
}
void Checker::check_if_let_name(Expr& e, std::optional<Type> expected) {
    e.m_StatementMatch = false;
    expression(e.m_Args[0]);
    if (aborted()) {
        return;
    }
    const auto& scrutinee = e.m_Args[0]->m_Type;
    const bool borrowed = scrutinee.Reference() && scrutinee.m_Element->m_Form == Type::Form::Optional;
    if (scrutinee.m_Form != Type::Form::Optional && !borrowed) {
        fail_nonthrowing(s, "E0102",
                         "`if let " + e.m_Arms[0]->m_Bindings[0] +
                             " = ..` requires an optional scrutinee, found '" +
                             display_type(scrutinee) + "'",
                         e.m_Args[0]->m_Span);
        return;
    }
    const Type payload = borrowed ? Type::Compose(scrutinee.m_Form, *scrutinee.m_Element->m_Element)
                                  : *scrutinee.m_Element;
    ChargeValueResults(program, s, payload, e.m_Span);
    if (aborted()) {
        return;
    }
    bool all_return = true;
    std::optional<Type> common = std::move(expected);
    const bool outer_form = std::exchange(if_statement_form_needed, false);
    auto& then = *e.m_Arms[0];
    scopes.Push();
    then.m_Symbols = {symbols_.Bind(then.m_Bindings[0], payload, false, then.m_Span)};
    then.m_Types = {payload};
    match_arm_body(then, common, false, all_return, true);
    scopes.Pop();
    if (aborted()) {
        if_statement_form_needed = outer_form;
        return;
    }
    scopes.Push();
    match_arm_body(*e.m_Arms[1], common, false, all_return, true);
    scopes.Pop();
    if_statement_form_needed = outer_form;
    if (aborted()) {
        return;
    }
    if_arms_done(e, common, all_return, true);
}
E Checker::local_name(const std::string& name, int symbol, const Type& type, Span span) const {
    auto e = make_expr();
    e->m_Kind = Expr::Kind::Name;
    e->m_Text = name;
    e->m_Symbol = symbol;
    e->m_Type = type;
    e->m_Span = span;
    e->m_IsPlace = true;
    e->m_MutablePlace = true;
    return e;
}
bool Checker::if_form(const Expr& e) {
    return e.m_Kind == Expr::Kind::Match && (e.m_Text == "if" || e.m_Text == "if let") &&
           e.m_Arms.size() == 2;
}
// An arm's statements followed by what it does with its value (a never call stays a call).
S Checker::arm_block(MatchArm& arm, const ArmTarget& target) {
    auto block = MakeStmt();
    block->m_Kind = Stmt::Kind::Block;
    block->m_Span = arm.m_Span;
    if (arm.m_Body) {
        for (auto& st : arm.m_Body->m_Statements) {
            block->m_Statements.push_back(std::move(st));
        }
    }
    if (arm.m_Expr) {
        E value = std::move(arm.m_Expr);
        const Span span = value->m_Span;
        if (if_form(*value)) {
            block->m_Statements.push_back(if_statement(*value, target));
        } else if (arm.m_Terminates || target.kind == ArmTarget::Discard) {
            auto st = MakeStmt();
            st->m_Kind = arm.m_Terminates ? Stmt::Kind::Expression : Stmt::Kind::Discard;
            st->m_Span = span;
            st->m_Expr = std::move(value);
            block->m_Statements.push_back(std::move(st));
        } else {
            auto st = MakeStmt();
            st->m_Kind = Stmt::Kind::Assign;
            st->m_Op = "=";
            st->m_Span = span;
            st->m_Type = target.type;
            st->m_Place = local_name(target.name, target.symbol, target.type, span);
            st->m_Expr = std::move(value);
            block->m_Statements.push_back(std::move(st));
        }
    }
    return block;
}
// D1121: the statement form of the checked `if` expression `e`: an `if` / `if let`
// statement (a `match` statement for an `if let` pattern) whose arms run their statements
// and then assign or discard their value; an `else if` value nests the same way.
S Checker::if_statement(Expr& e, const ArmTarget& target) {
    std::erase(statement_forms, &e);
    auto st = MakeStmt();
    st->m_Span = e.m_Span;
    auto& then = *e.m_Arms[0];
    auto& otherwise = *e.m_Arms[1];
    if (e.m_Text == "if") {
        st->m_Kind = Stmt::Kind::If;
        st->m_Condition = std::move(e.m_Args[0]);
        st->m_Body = arm_block(then, target);
        st->m_Otherwise = arm_block(otherwise, target);
        return st;
    }
    if (if_let_name(e)) {
        st->m_Kind = Stmt::Kind::IfLet;
        st->m_Name = then.m_Bindings[0];
        st->m_Symbol = then.m_Symbols[0];
        st->m_Type = then.m_Types[0];
        st->m_Condition = std::move(e.m_Args[0]);
        st->m_Body = arm_block(then, target);
        st->m_Otherwise = arm_block(otherwise, target);
        return st;
    }
    auto match = make_expr();
    match->m_Kind = Expr::Kind::Match;
    match->m_Span = e.m_Span;
    match->m_Type = Type{"void"};
    match->m_StatementMatch = true;
    match->m_Args = std::move(e.m_Args);
    for (auto& arm : e.m_Arms) {
        arm->m_Body = arm_block(*arm, target);
        arm->m_Terminates = false;
    }
    match->m_Arms = std::move(e.m_Arms);
    st->m_Kind = Stmt::Kind::Match;
    st->m_IfLetPattern = true;
    st->m_Expr = std::move(match);
    return st;
}
// D1125: what the statement evaluates before a hoisted `if` must not observe its arms or
// be observed by them: constants, reads of immutable locals (not through a `&mut` or a raw
// pointer), member paths of those, and borrows of a local path (an address only).
bool Checker::inert_path(const Expr& e) {
    if (e.m_Kind == Expr::Kind::Name) {
        return true;
    }
    return e.m_Kind == Expr::Kind::Member && !e.m_Args.empty() &&
           e.m_Args[0]->m_Type.m_Form != Type::Form::MutableReference && !e.m_Args[0]->m_Type.Pointer() &&
           inert_path(*e.m_Args[0]);
}
bool Checker::inert_operand(const Expr& e) {
    switch (e.m_Kind) {
    case Expr::Kind::Integer:
    case Expr::Kind::Float:
    case Expr::Kind::Boolean:
    case Expr::Kind::Null:
        return true;
    case Expr::Kind::Name:
        return !e.m_IsPlace || !e.m_MutablePlace;
    case Expr::Kind::Member:
        return inert_path(e) && inert_operand(*e.m_Args[0]);
    case Expr::Kind::Borrow:
        return !e.m_Args.empty() && inert_path(*e.m_Args[0]);
    default:
        return static_cast<bool>(e.m_Constant);
    }
}
// D1121: the block statement at `i` holds a statement-form `if` (registered past `mark`)
// as its whole value: `let x = if ..;` becomes `let x;` (no initializer: the lowering and
// the borrow check take it as moved out) then the `if` statement assigning x; `return if
// ..;` assigns a fresh `$if` local first; `discard if ..;` discards in each arm; `x = if
// ..;` assigns x. Returns the index of the last statement it made. Any other place stays
// E0901.
size_t Checker::if_statement_form(Stmt& block, size_t i, size_t mark) {
    Stmt& child = *block.m_Statements[i];
    const auto registered = [&](const Expr* e) {
        return e && std::find(statement_forms.begin() + static_cast<std::ptrdiff_t>(mark),
                              statement_forms.end(), e) != statement_forms.end();
    };
    const auto at = [&](size_t k) {
        return block.m_Statements.begin() + static_cast<std::ptrdiff_t>(k);
    };
    Expr* top = child.m_Expr.Get();
    if (registered(top)) {
        if (child.m_Kind == Stmt::Kind::Binding && !child.m_Destructure && !child.m_DestructurePart) {
            const ArmTarget target{ArmTarget::Assign, child.m_Name, child.m_Symbol, child.m_Type};
            auto form = if_statement(*child.m_Expr, target);
            child.m_Expr = nullptr;
            child.m_Annotation = child.m_Type;
            child.m_MutableBinding = true;
            block.m_Statements.insert(at(i + 1), std::move(form));
            ++i;
        } else if (child.m_Kind == Stmt::Kind::Return) {
            const Type type = top->m_Type;
            const std::string name = "$if" + std::to_string(++if_form_locals);
            auto local = MakeStmt();
            local->m_Kind = Stmt::Kind::Binding;
            local->m_Span = top->m_Span;
            local->m_Name = name;
            local->m_Type = type;
            local->m_Annotation = type;
            local->m_MutableBinding = true;
            local->m_Symbol = symbols_.Bind(name, type, true, top->m_Span);
            const ArmTarget target{ArmTarget::Assign, name, local->m_Symbol, type};
            auto form = if_statement(*child.m_Expr, target);
            E read = local_name(name, local->m_Symbol, type, top->m_Span);
            if (type.NeedsCleanup() || !type.Copyable()) {
                auto moved = make_expr();
                moved->m_Kind = Expr::Kind::Move;
                moved->m_Text = "move";
                moved->m_Type = type;
                moved->m_Span = read->m_Span;
                moved->m_Args.push_back(std::move(read));
                read = std::move(moved);
            }
            child.m_Expr = std::move(read);
            block.m_Statements.insert(at(i), std::move(form));
            block.m_Statements.insert(at(i), std::move(local));
            i += 2;
        } else if (child.m_Kind == Stmt::Kind::Discard || child.m_Kind == Stmt::Kind::Expression) {
            const ArmTarget target{ArmTarget::Discard, "", -1, top->m_Type};
            block.m_Statements[i] = if_statement(*child.m_Expr, target);
        } else if (child.m_Kind == Stmt::Kind::Assign && child.m_Op == "=" && child.m_Place &&
                   child.m_Place->m_Kind == Expr::Kind::Name && child.m_Place->m_Symbol >= 0 &&
                   child.m_Place->m_LinkName.Empty()) {
            const ArmTarget target{ArmTarget::Assign, child.m_Place->m_Text, child.m_Place->m_Symbol,
                                   child.m_Place->m_Type};
            block.m_Statements[i] = if_statement(*child.m_Expr, target);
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
            statement_forms.back()->m_Span);
        return i;
    }
    return i;
}
void Checker::check_match(Expr& e, std::optional<Type> expected, bool statement_context) {
    if (e.m_Text == "if") {
        check_if_expression(e, std::move(expected));
        return;
    }
    if (if_let_name(e)) {
        check_if_let_name(e, std::move(expected));
        return;
    }
    e.m_StatementMatch = statement_context;
    expression(e.m_Args[0]);
    if (aborted()) {
        return;
    }
    const bool borrowed = e.m_Args[0]->m_Type.Reference();
    const auto& type = borrowed ? *e.m_Args[0]->m_Type.m_Element : e.m_Args[0]->m_Type;
    if (std::ranges::any_of(e.m_Arms,
                            [](const auto& a) { return a && !a->m_Alternatives.empty(); })) {
        std::vector<AstPtr<MatchArm>> expanded;
        expanded.reserve(e.m_Arms.size() * 2);
        uint32_t next_or_group = 1;
        for (auto& arm : e.m_Arms) {
            if (!arm || arm->m_Alternatives.empty()) {
                expanded.push_back(std::move(arm));
                continue;
            }
            const uint32_t gid = next_or_group++;
            auto alts = std::move(arm->m_Alternatives);
            arm->m_Alternatives.clear();
            arm->m_OrGroup = gid;
            std::vector<AstPtr<MatchArm>> cloned_alts;
            cloned_alts.reserve(alts.size());
            for (const auto& alt : alts) {
                auto copy = MakeMatchArm();
                copy->m_Span = alt.m_Span;
                copy->m_Variant = alt.m_Variant;
                copy->m_Fields = alt.m_Fields;
                copy->m_Bindings = alt.m_Bindings;
                copy->m_PayloadPatterns = alt.m_PayloadPatterns;
                copy->m_Positional = alt.m_Positional;
                copy->m_OrGroup = gid;
                copy->m_TargetConditions = arm->m_TargetConditions;
                if (arm->m_Guard) {
                    copy->m_Guard = CloneAstExpr(*arm->m_Guard);
                }
                if (arm->m_Expr) {
                    copy->m_Expr = CloneAstExpr(*arm->m_Expr);
                }
                if (arm->m_Body) {
                    copy->m_Body = CloneAstStmt(*arm->m_Body);
                }
                cloned_alts.push_back(std::move(copy));
            }
            expanded.push_back(std::move(arm));
            for (auto& copy : cloned_alts) {
                expanded.push_back(std::move(copy));
            }
        }
        e.m_Arms = std::move(expanded);
    }
    if (type.Integer() || type.Character()) {
        check_value_match(e, type, std::move(expected), statement_context);
        return;
    }
    const auto* d = DistinctStructure(program, type);
    if (d && d->m_CEnum) {
        // R6a.7 slice 3 (spec 14): an open c enum matches its raw value; `.name` arms are
        // its constants, and `_` is required even when every constant is listed (E0604).
        const bool fallback = std::ranges::any_of(
            e.m_Arms, [](const auto& arm) { return arm->m_Wildcard && !arm->m_Guard; });
        if (!fallback) {
            fail_nonthrowing(
                s, "E0604",
                "a match on c enum '" + d->m_Name + "' needs a `_` arm: any " +
                    display_type(d->m_Fields[0].m_Type) + " value is a valid '" + d->m_Name + "'",
                e.m_Span);
            return;
        }
        const Type repr = d->m_Fields[0].m_Type;
        const Type enum_type = type; // `type` views e.args[0], rewrapped below
        dereference(e.m_Args[0]);
        if (aborted()) {
            return;
        }
        auto wrapped = make_expr();
        wrapped->m_Kind = Expr::Kind::PointerMethod;
        wrapped->m_Text = "distinct_repr";
        wrapped->m_Span = e.m_Args[0]->m_Span;
        wrapped->m_Type = repr;
        wrapped->m_Args.push_back(std::move(e.m_Args[0]));
        e.m_Args[0] = std::move(wrapped);
        for (auto& arm : e.m_Arms) {
            if (arm->m_Variant.empty()) {
                continue;
            }
            const auto [_, member] = c_enum_member(arm->m_Variant, enum_type);
            if (!member || !arm->m_Fields.empty()) {
                fail_nonthrowing(s, "E0100",
                                 "c enum '" + d->m_Name + "' has no constant '" +
                                     arm->m_Variant.substr(1) + "'",
                                 arm->m_Span);
                return;
            }
            MatchArm::ValuePattern pattern;
            pattern.m_Span = arm->m_Span;
            pattern.m_Low = c_enum_literal(*member, arm->m_Span);
            arm->m_Values.push_back(std::move(pattern));
            arm->m_Variant.clear();
        }
        check_value_match(e, repr, std::move(expected), statement_context);
        return;
    }
    if (TupleStructure(program, type) ||
        (type.m_Form == Type::Form::Named && (!type.m_Traits || !type.m_Traits->m_Enumeration) &&
         (!d || !d->m_CEnum) && program.m_Structures && program.m_Structures->contains(type.m_Name))) {
        check_struct_match(e, type, borrowed, std::move(expected), statement_context);
        return;
    }
    if (type.m_Form == Type::Form::Optional) {
        // RF2.d.6 (D1100): `if let _ = opt` is the match `{ _ => A, _ => B }` (spec 7,
        // D-C221): `_` matches always, so it never tests presence. Say what does.
        const bool if_let_wildcard =
            e.m_Arms.size() == 2 && e.m_Arms[0]->m_Wildcard && e.m_Arms[1]->m_Wildcard;
        fail_nonthrowing(
            s, "E0102",
            if_let_wildcard
                ? "`if let _` / `while let _` on an optional never tests presence (`_` is the "
                  "catch-all pattern); write `if (value != null) { .. }`, or bind the "
                  "payload with `if let x = value { .. }`"
                : "match requires a tagged enum scrutinee; unwrap an optional with `if "
                  "let x = value { .. } else { .. }` or `value ?? fallback`",
            e.m_Span);
        return;
    }
    if (!type.m_Traits || !type.m_Traits->m_Enumeration) {
        fail_nonthrowing(s, "E0102", "match requires a tagged enum, tuple, or struct scrutinee",
                         e.m_Span);
        return;
    }
    const auto& enumeration = *program.m_Enumerations->at(type.m_Name);
    std::set<size_t> covered;
    const exhaustive::Space space(program);
    std::vector<exhaustive::Row> rows; // unguarded arms, for E0310
    bool wildcard = false;
    bool all_return = true;
    std::optional<Type> common = std::move(expected);
    std::unordered_map<uint32_t, std::map<std::string, Type>> or_group_bindings;
    for (auto& arm : e.m_Arms) {
        if (wildcard) {
            fail_nonthrowing(s, "E0311", "a match arm after the catch-all is unreachable",
                             arm->m_Span);
            return;
        }
        scopes.Push();
        struct ScopePop {
            decltype(scopes)& s;
            ~ScopePop() { s.Pop(); }
        } arm_scope{scopes};
        // A borrowed scrutinee leaves nested results with their owner (R4a.7, D148): an
        // ignored or omitted payload discards nothing.
        if (arm->m_Wildcard) {
            for (size_t v = 0; v < enumeration.m_Variants.size() && !borrowed; ++v) {
                if (!covered.contains(v)) {
                    for (const auto& field : enumeration.m_Variants[v].m_Fields) {
                        if (field.m_Type.ContainsResult()) {
                            fail_nonthrowing(
                                s, "E0301",
                                "a catch-all cannot silently discard a nested result; bind "
                                "and handle it or explicitly discard the scrutinee",
                                arm->m_Span);
                            return;
                        } else if (field.m_Type.ContainsLinear()) {
                            FailUnconsumed(program, s, field.m_Type,
                                            "a catch-all cannot drop a linear payload; bind it",
                                            arm->m_Span);
                            return;
                        }
                    }
                }
            }
            wildcard = !arm->m_Guard;
            if (wildcard) {
                rows.push_back({exhaustive::Pat{}});
            }
        } else {
            if (!arm->m_Values.empty() || arm->m_IsStructPattern) {
                fail_nonthrowing(s, "E0102",
                                 "expected enum variant pattern for '" + display_type(type) + "'",
                                 arm->m_Span);
                return;
            }
            // D486: a variant arm of an owned match takes the value apart (payload moved
            // out or dropped field by field), which would skip the enum's destructor.
            if (!borrowed && enumeration.HasDestructor()) {
                fail_nonthrowing(
                    s, "E0206",
                    "cannot match '" + enumeration.m_Name +
                        "' by value: it has a custom destructor (match a borrow instead)",
                    arm->m_Span);
                return;
            }
            if ((type.m_Form == Type::Form::Result) != arm->m_Positional) {
                fail_nonthrowing(
                    s, "E0102",
                    "result patterns use ok(...) / err(...); enum patterns use .variant",
                    arm->m_Span);
                return;
            }
            auto variant = variant_named(arm->m_Variant, arm->m_Span, type);
            if (aborted() || !variant) {
                return;
            }
            arm->m_VariantIndex = variant->second;
            WarnVariantDeprecated(program, unit, s, enumeration, arm->m_VariantIndex, arm->m_Span);
            CheckVariantGate(s,*arm, enumeration.m_Variants[arm->m_VariantIndex]);
            if (aborted()) {
                return;
            }
            links_.IndexVariant(arm->m_Variant, arm->m_Span, enumeration, arm->m_VariantIndex);
            if (type.m_Form == Type::Form::Result &&
                arm->m_Fields.size() != enumeration.m_Variants[arm->m_VariantIndex].m_Fields.size()) {
                fail_nonthrowing(s, "E0102",
                                 "result pattern payload count does not match its variant",
                                 arm->m_Span);
                return;
            }
            const bool has_subpatterns = !arm->m_PayloadPatterns.empty();
            exhaustive::Pat arm_pattern{
                exhaustive::Pat::Kind::kCtor, arm->m_VariantIndex, {}, {}};
            arm_pattern.subs.resize(enumeration.m_Variants[arm->m_VariantIndex].m_Fields.size());
            if (has_subpatterns) {
                arm->m_FieldPaths.clear();
                arm->m_FieldTests.clear();
                arm->m_DropPaths.clear();
                arm->m_Symbols.clear();
                arm->m_Types.clear();
                std::set<size_t> fields;
                bool refutable = false;
                std::vector<std::string> leaf_bindings;
                for (size_t i = 0; i < arm->m_Fields.size(); ++i) {
                    auto [field, index] = variant_field(enumeration, arm->m_VariantIndex,
                                                        arm->m_Fields[i], arm->m_Span);
                    if (aborted() || !field) {
                        return;
                    }
                    if (!fields.insert(index).second) {
                        fail_nonthrowing(s, "E0101", "duplicate payload field in match pattern",
                                         arm->m_Span);
                        return;
                    }
                    arm->m_FieldIndices.push_back(index);
                    check_match_subpattern(*arm, *arm->m_PayloadPatterns[i], field->m_Type,
                                           borrowed, e.m_Args[0]->m_Type.m_Form, {index}, refutable,
                                           leaf_bindings);
                    if (aborted()) {
                        return;
                    }
                    arm_pattern.subs[index] =
                        space.Lower(*arm->m_PayloadPatterns[i], field->m_Type);
                }
                arm->m_Bindings = std::move(leaf_bindings);
                const auto& payload = enumeration.m_Variants[arm->m_VariantIndex].m_Fields;
                for (size_t i = 0; i < payload.size(); ++i) {
                    if (!borrowed && !fields.contains(i)) {
                        if (payload[i].m_Type.ContainsResult()) {
                            fail_nonthrowing(
                                s, "E0301",
                                "a result-bearing payload field cannot be omitted from a "
                                "match pattern",
                                arm->m_Span);
                            return;
                        } else if (payload[i].m_Type.ContainsLinear()) {
                            FailUnconsumed(program, s, payload[i].m_Type,
                                            "a linear payload field cannot be omitted from a "
                                            "match pattern",
                                            arm->m_Span);
                            return;
                        } else if (MayNeedDrop(payload[i].m_Type)) {
                            arm->m_DropPaths.push_back({{i}, payload[i].m_Type});
                        }
                    }
                }
                if (arm->m_Guard || refutable ? covered.contains(arm->m_VariantIndex)
                                            : !covered.insert(arm->m_VariantIndex).second) {
                    fail_nonthrowing(s, "E0311", "duplicate enum match arm", arm->m_Span);
                    return;
                }
            } else {
                // D649: a guarded arm covers nothing; after an unguarded arm of its variant it
                // is unreachable.
                if (arm->m_Guard ? covered.contains(arm->m_VariantIndex)
                               : !covered.insert(arm->m_VariantIndex).second) {
                    fail_nonthrowing(s, "E0311", "duplicate enum match arm", arm->m_Span);
                    return;
                }
                std::set<size_t> fields;
                for (size_t i = 0; i < arm->m_Fields.size(); ++i) {
                    auto [field, index] = variant_field(enumeration, arm->m_VariantIndex,
                                                        arm->m_Fields[i], arm->m_Span);
                    if (aborted() || !field) {
                        return;
                    }
                    if (!fields.insert(index).second) {
                        fail_nonthrowing(s, "E0101", "duplicate payload field in match pattern",
                                         arm->m_Span);
                        return;
                    }
                    arm->m_FieldIndices.push_back(index);
                    auto binding_type = borrowed
                                            ? Type::Compose(e.m_Args[0]->m_Type.m_Form, field->m_Type)
                                            : field->m_Type;
                    arm->m_Types.push_back(binding_type);
                    ChargeValueResults(program, s, binding_type, arm->m_Span);
                    if (aborted()) {
                        return;
                    }
                    arm->m_Symbols.push_back(
                        arm->m_Bindings[i] == "_"
                            ? -1
                            : symbols_.Bind(arm->m_Bindings[i], binding_type, false, arm->m_Span));
                    if (!borrowed && arm->m_Bindings[i] == "_" && field->m_Type.ContainsResult()) {
                        fail_nonthrowing(
                            s, "E0301",
                            "a nested result payload must be bound and handled or explicitly "
                            "discarded",
                            arm->m_Span);
                        return;
                    } else if (!borrowed && arm->m_Bindings[i] == "_" &&
                               field->m_Type.ContainsLinear()) {
                        FailUnconsumed(program, s, field->m_Type, "a linear payload cannot be bound to `_`",
                                        arm->m_Span);
                        return;
                    }
                }
                const auto& payload = enumeration.m_Variants[arm->m_VariantIndex].m_Fields;
                for (size_t i = 0; i < payload.size(); ++i) {
                    if (!borrowed && !fields.contains(i) && payload[i].m_Type.ContainsResult()) {
                        fail_nonthrowing(
                            s, "E0301",
                            "a result-bearing payload field cannot be omitted from a match "
                            "pattern",
                            arm->m_Span);
                        return;
                    } else if (!borrowed && !fields.contains(i) &&
                               payload[i].m_Type.ContainsLinear()) {
                        FailUnconsumed(program, s, payload[i].m_Type,
                                        "a linear payload field cannot be omitted from a match "
                                        "pattern",
                                        arm->m_Span);
                        return;
                    }
                }
            }
            if (!arm->m_Guard) {
                rows.push_back({std::move(arm_pattern)});
            }
            if (arm->m_OrGroup != 0) {
                std::map<std::string, Type> cur_bindings;
                for (size_t i = 0; i < arm->m_Bindings.size() && i < arm->m_Symbols.size() &&
                                   i < arm->m_Types.size();
                     ++i) {
                    if (arm->m_Symbols[i] >= 0 && arm->m_Bindings[i] != "_") {
                        cur_bindings.emplace(arm->m_Bindings[i], arm->m_Types[i]);
                    }
                }
                auto [git, inserted] = or_group_bindings.emplace(arm->m_OrGroup, cur_bindings);
                if (!inserted) {
                    if (git->second.size() != cur_bindings.size()) {
                        fail_nonthrowing(s, "E0102",
                                         "alternative patterns in `|` must bind the same names",
                                         arm->m_Span);
                        return;
                    }
                    for (const auto& [bname, bty] : cur_bindings) {
                        const auto fit = git->second.find(bname);
                        if (fit == git->second.end()) {
                            fail_nonthrowing(
                                s, "E0102",
                                "alternative patterns in `|` bind mismatched name '" + bname + "'",
                                arm->m_Span);
                            return;
                        }
                        if (fit->second != bty) {
                            fail_nonthrowing(s, "E0102",
                                             "alternative patterns in `|` bind '" + bname +
                                                 "' with mismatched types (`" +
                                                 display_type(fit->second) + "` vs `" +
                                                 display_type(bty) + "`)",
                                             arm->m_Span);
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
        match_arm_body(*arm, common, statement_context, all_return, e.m_Text == "if let");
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
                e.m_Span);
            return;
        }
    }
    e.m_Type = common.value_or(Type{"void"});
    e.m_Terminates = all_return;
}
// L8 (D649): the guard runs with the arm's bindings in scope and must not move anything
// (a failed guard re-dispatches to later arms, which still see the scrutinee whole).
const Expr* Checker::guard_move(const Expr& e) {
    if (e.m_Kind == Expr::Kind::Move) {
        return &e;
    }
    for (const auto& arg : e.m_Args) {
        if (const Expr* found = arg ? guard_move(*arg) : nullptr) {
            return found;
        }
    }
    return nullptr;
}
void Checker::match_guard(MatchArm& arm) {
    if (!arm.m_Guard) {
        return;
    }
    expression(arm.m_Guard, Type{"bool"});
    if (aborted()) {
        return;
    }
    if (arm.m_Guard->m_Type != Type{"bool"}) {
        fail_nonthrowing(s, "E0102",
                         "a match guard must be 'bool', found '" + display_type(arm.m_Guard->m_Type) +
                             "'",
                         arm.m_Guard->m_Span);
        return;
    }
    if (const Expr* moved = guard_move(*arm.m_Guard)) {
        fail_nonthrowing(s, "E0313",
                         "a match guard cannot move a value; borrow it or test a copy instead",
                         moved->m_Span);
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
    const Stmt& body = *arm.m_Body;
    bool straight = body.m_Kind == Stmt::Kind::Block;
    bool loop_exit = false;
    if (straight) {
        for (const auto& st : body.m_Statements) {
            if (!st) {
                continue;
            }
            switch (st->m_Kind) {
            case Stmt::Kind::Binding:
            case Stmt::Kind::Assign:
            case Stmt::Kind::Expression:
            case Stmt::Kind::Discard:
            case Stmt::Kind::Return:
                break;
            case Stmt::Kind::Break:
            case Stmt::Kind::Continue:
                loop_exit = true;
                straight = false;
                break;
            default:
                straight = false;
                break;
            }
        }
    }
    if (arm.m_Expr) { // D1107: statements before an `if` arm's value
        if (arm.m_Terminates || loop_exit) {
            fail_nonthrowing(
                s, "E0102",
                "this `if` expression arm always leaves (`return` / `break` / a panic) "
                "before its value, so the value is never reached; remove the value or "
                "the leaving statement",
                arm.m_Span);
            return;
        }
        if_statement_form_needed = if_statement_form_needed || !straight;
        return;
    }
    if (arm.m_Terminates && straight) {
        return;
    }
    if (if_arm) {
        if (!arm.m_Terminates && !loop_exit) {
            fail_nonthrowing(
                s, "E0102",
                "an `if` expression arm must end in its value (an expression without "
                "`;`: `{ a }`) or leave with `return`, `break` or a panic",
                arm.m_Span);
            return;
        }
        // D1121: it leaves after nested control flow, or with `break` / `continue`.
        arm.m_Terminates = true;
        if_statement_form_needed = true;
        return;
    }
    if (!arm.m_Terminates && !loop_exit) {
        fail_nonthrowing(
            s, "E0102",
            if_arm ? "an `if` expression arm must end in its value (an expression without "
                     "`;`: `{ a }`) or leave with `return` or a panic"
                   : "a block arm of a value-producing match must leave with `return` or "
                     "a panic (blocks yield no value); give the value as an expression "
                     "arm `pattern => value,`",
            arm.m_Span);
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
        arm.m_Span);
    return;
}
// D1107: an expression arm (or an `if` arm's value) that calls a `never` fn (a panic,
// `process::exit`) leaves: it joins any arm type, like a leaving block arm. Such a call's
// natural type is void (Function::never_result), so a void call is checked without the
// arms' expected type and leaves when the checked call terminates.
bool Checker::void_call_value(const E& value) {
    if (value->m_Kind != Expr::Kind::Call && value->m_Kind != Expr::Kind::MethodCall) {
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
    if (arm.m_Body) {
        arm.m_Terminates = statement(*arm.m_Body, false);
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
    if (arm.m_Expr) {
        const bool is_void_call = !statement_context && void_call_value(arm.m_Expr);
        if (aborted()) {
            return;
        }
        if (is_void_call) {
            expression(arm.m_Expr);
            if (aborted()) {
                return;
            }
            arm.m_Terminates = arm.m_Expr->m_Terminates;
            arm_type = arm.m_Expr->m_Type;
        } else {
            expression(arm.m_Expr, common);
            if (aborted()) {
                return;
            }
            arm_type = arm.m_Expr->m_Type;
        }
    }
    if (!arm.m_Terminates) {
        if (!common) {
            common = arm_type;
        } else if (*common != arm_type) {
            fail_nonthrowing(
                s, "E0102",
                if_arm ? "`if` expression arms must have a common type: found '" +
                             display_type(*common) + "' and '" + display_type(arm_type) + "'"
                       : "match arms must have a common result type",
                arm.m_Span);
            return;
        }
    }
    all_return = all_return && arm.m_Terminates;
}
// Integer / char match (R2.2, D539-D543): literal, inclusive-range and or-patterns. Patterns
// never overlap (E0311), so lowering may test them in any order; without `_` the patterns
// must cover the whole domain (E0310).
void Checker::check_value_match(Expr& e, const Type& type, std::optional<Type> expected,
                       bool statement_context) {
    if (e.m_Args[0]->m_Type.Reference()) {
        fail_nonthrowing(s, "E0102",
                         "integer and char matches take a value; dereference the scrutinee",
                         e.m_Args[0]->m_Span);
        return;
    }
    MatchIntervals matches;
    bool wildcard = false;
    bool all_return = true;
    std::optional<Type> common = std::move(expected);
    size_t arm_index = 0;
    for (auto& arm : e.m_Arms) {
        ++arm_index;
        if (wildcard) {
            fail_nonthrowing(s, "E0311", "a match arm after the catch-all is unreachable",
                             arm->m_Span);
            return;
        }
        if (arm->m_Wildcard) {
            wildcard = !arm->m_Guard;
        } else if (arm->m_Values.empty()) {
            fail_nonthrowing(s, "E0102",
                             "a " + display_type(type) +
                                 " match takes literal, `a..=b` range or `_` patterns",
                             arm->m_Span);
            return;
        }
        for (auto& pattern : arm->m_Values) {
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
            const Wide low = bound(pattern.m_Low);
            if (aborted()) {
                return;
            }
            const Wide high = pattern.m_High ? bound(pattern.m_High) : low;
            if (aborted()) {
                return;
            }
            matches.Add(s, pattern, low, high, arm_index, arm->m_Guard != nullptr);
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
        match_arm_body(*arm, common, statement_context, all_return, e.m_Text == "if let");
        if (aborted()) {
            return;
        }
    }
    matches.Check(program, s, type, wildcard, e.m_Span);
    if (aborted()) {
        return;
    }
    e.m_Type = common.value_or(Type{"void"});
    e.m_Terminates = all_return;
}

}  // namespace Agni
