#include "lowering/backend.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Type.hpp"
#include "model/WideConstant.hpp"
#include "model/WideDecimal.hpp"

#include <algorithm>
#include <cstddef>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace Agni::lowering {
// Spill slot and drop flags for an owned scrutinee, one set per match expression. The spill slot
// is a pooled statement slot: arms copy bindings out of it, and every drop that reads it (the
// wildcard's whole value, unbound fields) runs on the arm's exits, inside the statement.
const Backend::MatchSlot& Backend::match_slot(const Expr& e, const Enumeration& enumeration) {
    // Each match is lowered once; a second lowering could find its pooled slot handed back.
    if (matches.count(&e) != 0) {
        fail_internal("internal error: match lowered twice");
        static const MatchSlot k_Empty{};
        return k_Empty;
    }
    auto name = "%match" + std::to_string(matches.size());
    MatchSlot storage{statement_slot(enumeration.m_Type), fn.flag(name + ".live"), {}};
    for (size_t v = 0; v < enumeration.m_Variants.size(); ++v) {
        std::vector<Addr> flags;
        for (size_t f = 0; f < enumeration.m_Variants[v].m_Fields.size(); ++f) {
            // Only a field that needs cleanup gets a flag; the others are never read.
            if (enumeration.m_Variants[v].m_Fields[f].m_Type.NeedsCleanup()) {
                flags.push_back(
                    fn.flag(name + ".field" + std::to_string(v) + "." + std::to_string(f)));
            } else {
                flags.emplace_back();
            }
        }
        storage.fields.push_back(std::move(flags));
    }
    return matches.emplace(&e, std::move(storage)).first->second;
}
// Integer / char match (R2.2): literals -> one `switch`, ranges -> `v - low <=u high - low`
// tests on the default edge. The checker rejects overlaps, so test order is free.
// D1107: an `if` expression arm `{ statements.. value }` runs its statements in the arm's
// scope (the caller's scopes.back()), so the value sees their bindings and they drop with the
// arm after the value is taken; a body without a value is a leaving block arm (D1068).
void Backend::arm_statements(const MatchArm& arm) {
    auto saved_pending = std::move(pending_temporaries);
    pending_temporaries.clear();
    const size_t base = scopes.back().size();
    const size_t saved_count = saved_pending.size();
    for (const auto& resource : saved_pending) {
        scopes.back().push_back(CleanupAction{resource});
    }
    if (!arm.m_Expr) {
        statement(*arm.m_Body);
    } else {
        for (const auto& inner : arm.m_Body->m_Statements) {
            if (fn.ended()) {
                break;
            }
            statement(*inner);
        }
    }
    if (scopes.back().size() >= base + saved_count) {
        const auto first = scopes.back().begin() + static_cast<std::ptrdiff_t>(base);
        scopes.back().erase(first, first + static_cast<std::ptrdiff_t>(saved_count));
    }
    pending_temporaries = std::move(saved_pending);
}
// D1107: a value arm that calls a `never` fn (a panic) leaves like the `never` call statement.
void Backend::never_arm(const Expr& value) {
    discard(value);
    pending_temporaries.clear();
    fn.unreachable();
    fn.set_ended(true);
}
Value Backend::matching_values(const Expr& e, const Addr& dest) {
    const auto& type = e.m_Args[0]->m_Type;
    auto value = expression(*e.m_Args[0]);
    consume(*e.m_Args[0]);
    const auto width = ir(type);
    auto end = label(), invalid = label();
    std::vector<std::string> arms;
    auto fallback = invalid;
    for (const auto& arm : e.m_Arms) {
        arms.push_back(label());
        if (arm->m_Wildcard) {
            fallback = arms.back();
        }
    }
    const bool guarded =
        std::any_of(e.m_Arms.begin(), e.m_Arms.end(), [](const auto& arm) { return !!arm->m_Guard; });
    auto inside = [&](const MatchArm::ValuePattern& pattern) {
        const Wide low = *pattern.m_Low->m_Constant;
        if (pattern.Last() == low) {
            return fn.icmp(Pred::Eq, value, fn.integer(width, WideDecimal(low)));
        }
        auto offset = fn.binary(BinOp::Sub, value, fn.integer(width, WideDecimal(low)));
        return fn.icmp(Pred::Ule, offset, fn.integer(width, WideDecimal(pattern.Last() - low)));
    };
    // L8 (D649): with a guard, arms test in source order from `from` (a false guard of arm i
    // re-dispatches from i + 1); guard-free matches keep the one switch + range tests.
    auto ordered = [&](size_t from) {
        for (size_t j = from; j < e.m_Arms.size(); ++j) {
            if (e.m_Arms[j]->m_Wildcard) {
                jump(arms[j]);
                return;
            }
            for (const auto& pattern : e.m_Arms[j]->m_Values) {
                auto next = label();
                fn.br(inside(pattern), arms[j], next);
                begin(next);
            }
        }
        jump(invalid);
    };
    if (guarded) {
        ordered(0);
    } else {
        std::vector<std::pair<Value, std::string>> cases;
        std::vector<std::pair<const MatchArm::ValuePattern*, size_t>> ranges;
        for (size_t i = 0; i < e.m_Arms.size(); ++i) {
            for (const auto& pattern : e.m_Arms[i]->m_Values) {
                if (pattern.Last() != *pattern.m_Low->m_Constant) {
                    ranges.emplace_back(&pattern, i);
                } else {
                    cases.emplace_back(fn.integer(width, WideDecimal(*pattern.m_Low->m_Constant)), arms[i]);
                }
            }
        }
        auto otherwise = ranges.empty() ? fallback : label();
        fn.switch_(value, otherwise, cases);
        for (size_t r = 0; r < ranges.size(); ++r) {
            begin(otherwise);
            const auto& [pattern, arm] = ranges[r];
            otherwise = r + 1 < ranges.size() ? label() : fallback;
            fn.br(inside(*pattern), arms[arm], otherwise);
        }
    }
    std::map<size_t, std::string> retries;
    begin(invalid);
    fn.unreachable();
    auto outer_temporaries = pending_temporaries;
    if (e.m_StatementMatch) {
        scopes.emplace_back();
        for (const auto& resource : pending_temporaries) {
            scopes.back().push_back(resource);
        }
        pending_temporaries.clear();
        outer_temporaries.clear();
    }
    std::vector<std::pair<Value, std::string>> incoming;
    bool normal = false;
    for (size_t arm_index = 0; arm_index < e.m_Arms.size(); ++arm_index) {
        const auto& arm = *e.m_Arms[arm_index];
        begin(arms[arm_index]);
        pending_temporaries = outer_temporaries;
        scopes.emplace_back();
        if (arm.m_Guard) {
            match_guard(arm, arm_index, outer_temporaries, retries);
        }
        Value result;
        if (arm.m_Body) {
            arm_statements(arm);
        }
        if (arm.m_Expr && !fn.ended()) {
            if (arm.m_Terminates) {
                never_arm(*arm.m_Expr);
            } else if (dest) {
                into(*arm.m_Expr, dest);
                consume(*arm.m_Expr);
            } else {
                result = expression(*arm.m_Expr);
                consume(*arm.m_Expr);
            }
        }
        if (!fn.ended()) {
            while (pending_temporaries.size() > outer_temporaries.size()) {
                guarded_drop(pending_temporaries.back());
                pending_temporaries.pop_back();
            }
            cleanup_from(scopes.size() - 1);
            incoming.emplace_back(result, fn.current());
            normal = true;
            jump(end);
        }
        scopes.pop_back();
    }
    for (const auto& [from, at] : retries) {
        begin(at);
        ordered(from);
    }
    pending_temporaries = std::move(outer_temporaries);
    if (!normal) {
        if (e.m_StatementMatch) {
            scopes.pop_back();
        }
        fn.set_ended(true);
        return {};
    }
    begin(end);
    Value result;
    if (!dest && e.m_Type.m_Name != "void") {
        result = fn.phi(ir(e.m_Type), incoming);
    }
    if (e.m_StatementMatch) {
        cleanup_from(scopes.size() - 1);
        scopes.pop_back();
    }
    return result;
}
Addr Backend::match_field_path(Addr base, const std::vector<size_t>& path, size_t from) {
    for (size_t i = from; i < path.size(); ++i) {
        if ((path[i] & MatchArm::k_MatchVariantStep) != 0 && i + 1 < path.size()) {
            // A nested variant pattern: payload field path[i + 1] of variant v.
            const size_t variant = path[i] & ~MatchArm::k_MatchVariantStep;
            base = fn.field(base, variant + 1, path[i + 1]);
            ++i;
        } else {
            base = fn.field(base, path[i]);
        }
    }
    return base;
}
void Backend::test_match_fields(const MatchArm& arm, const Addr& base, bool variant_payload,
                                const std::string& pass_label, const std::string& fail_label) {
    if (arm.m_FieldTests.empty()) {
        jump(pass_label);
        return;
    }
    for (size_t t = 0; t < arm.m_FieldTests.size(); ++t) {
        const auto& ft = arm.m_FieldTests[t];
        const Addr field_addr =
            variant_payload
                ? match_field_path(fn.field(base, arm.m_VariantIndex + 1, ft.m_Path[0]), ft.m_Path, 1)
                : match_field_path(base, ft.m_Path, 0);
        const Enumeration* tag_enum = nullptr;
        if (ft.m_IsTag && ft.m_Type.m_Form == Type::Form::Named && program.m_Enumerations) {
            if (const auto en = program.m_Enumerations->find(ft.m_Type.m_Name);
                en != program.m_Enumerations->end() && en->second->HasBackingInt()) {
                tag_enum = en->second;
            }
        }
        const Value val = fn.load((ft.m_IsTag && !tag_enum) ? fn.field(field_addr, 0) : field_addr);
        const std::string next_test = t + 1 < arm.m_FieldTests.size() ? label() : pass_label;
        if (ft.m_IsTag) {
            const std::string tag_str =
                tag_enum ? WideDecimal(tag_enum->m_Variants.at(ft.m_Tag).m_DiscriminantValue)
                         : std::to_string(ft.m_Tag);
            const Value eq = fn.icmp(Pred::Eq, val, fn.integer(val.type, tag_str));
            fn.br(eq, next_test, fail_label);
        } else if (ft.m_IsBool) {
            const Value eq = fn.icmp(Pred::Eq, val, fn.integer(val.type, ft.m_BoolVal ? "1" : "0"));
            fn.br(eq, next_test, fail_label);
        } else {
            const auto width = val.type;
            for (size_t v = 0; v < ft.m_Ranges.size(); ++v) {
                const auto& r = ft.m_Ranges[v];
                Value cond;
                if (r.m_High == r.m_Low) {
                    cond = fn.icmp(Pred::Eq, val, fn.integer(width, WideDecimal(r.m_Low)));
                } else {
                    const Value off = fn.binary(BinOp::Sub, val, fn.integer(width, WideDecimal(r.m_Low)));
                    cond = fn.icmp(Pred::Ule, off, fn.integer(width, WideDecimal(r.m_High - r.m_Low)));
                }
                const std::string alt_fail = v + 1 < ft.m_Ranges.size() ? label() : fail_label;
                fn.br(cond, next_test, alt_fail);
                if (v + 1 < ft.m_Ranges.size()) {
                    begin(alt_fail);
                }
            }
        }
        if (t + 1 < arm.m_FieldTests.size()) {
            begin(next_test);
        }
    }
}
Value Backend::matching_struct(const Expr& e, const Addr& dest) {
    const bool borrowed = e.m_Args[0]->m_Type.Reference();
    const auto& type = borrowed ? *e.m_Args[0]->m_Type.m_Element : e.m_Args[0]->m_Type;
    Addr scrutinee;
    if (borrowed) {
        scrutinee = referent(*e.m_Args[0], type);
    } else {
        scrutinee = statement_slot(type);
        into(*e.m_Args[0], scrutinee);
        consume(*e.m_Args[0]);
    }
    auto end = label(), invalid = label();
    // Nested struct matches need distinct drop flags. Only enum matches allocate a MatchSlot.
    const std::string match_id = "%sm." + end;
    std::vector<std::string> arms(e.m_Arms.size());
    for (auto& arm_label : arms) {
        arm_label = label();
    }
    jump(e.m_Arms.empty() ? invalid : arms[0]);
    begin(invalid);
    fn.unreachable();
    auto outer_temporaries = pending_temporaries;
    if (e.m_StatementMatch) {
        scopes.emplace_back();
        for (const auto& resource : pending_temporaries) {
            scopes.back().push_back(resource);
        }
        pending_temporaries.clear();
        outer_temporaries.clear();
    }
    std::map<size_t, std::string> retries;
    std::vector<std::pair<Value, std::string>> incoming;
    bool normal = false;
    for (size_t arm_index = 0; arm_index < e.m_Arms.size(); ++arm_index) {
        const auto& arm = *e.m_Arms[arm_index];
        begin(arms[arm_index]);
        if (!arm.m_FieldTests.empty()) {
            auto [retry, fresh] = retries.try_emplace(arm_index + 1);
            if (fresh) {
                retry->second = label();
            }
            const auto pass = label();
            test_match_fields(arm, scrutinee, false, pass, retry->second);
            begin(pass);
        }
        pending_temporaries = outer_temporaries;
        scopes.emplace_back();
        for (size_t i = 0; i < arm.m_Symbols.size(); ++i) {
            if (arm.m_Symbols[i] >= 0) {
                statement_local(arm.m_Symbols[i], arm.m_Types[i]);
                if (debug() && i < arm.m_Bindings.size()) {
                    debug_variable(arm.m_Bindings[i], arm.m_Span.m_Start, arm.m_Types[i],
                                   locals.at(arm.m_Symbols[i]).slot.ptr, 0);
                }
            }
        }
        if (arm.m_Wildcard) {
            if (!borrowed && type.NeedsCleanup()) {
                auto wf = fn.flag(match_id + ".w" + std::to_string(arm_index));
                fn.store(fn.boolean(true), wf);
                scopes.back().push_back(ResourceSlot{scrutinee, wf, type});
            }
        } else {
            for (size_t i = 0; i < arm.m_Symbols.size(); ++i) {
                const int symbol = arm.m_Symbols[i];
                if (symbol < 0) {
                    continue;
                }
                const Addr ptr = match_field_path(scrutinee, arm.m_FieldPaths[i]);
                if (borrowed) {
                    fn.store(ptr.value(types), place(symbol));
                } else {
                    transfer(place(symbol), ptr, arm.m_Types[i]);
                    if (arm.m_Types[i].NeedsCleanup()) {
                        fn.store(fn.boolean(true), locals.at(symbol).live);
                        reset_moved(symbol);
                        scopes.back().push_back(local_resource(symbol, arm.m_Types[i]));
                    }
                }
            }
            if (!borrowed) {
                for (size_t d = 0; d < arm.m_DropPaths.size(); ++d) {
                    const auto& [dpath, dty] = arm.m_DropPaths[d];
                    if (!dty.NeedsCleanup()) {
                        continue; // generic path; this instance's type needs no drop
                    }
                    auto df = fn.flag(match_id + ".d" + std::to_string(arm_index) + "." +
                                      std::to_string(d));
                    fn.store(fn.boolean(true), df);
                    const Addr ptr = match_field_path(scrutinee, dpath);
                    scopes.back().push_back(ResourceSlot{ptr, df, dty});
                }
            }
        }
        if (arm.m_Guard) {
            match_guard(arm, arm_index, outer_temporaries, retries);
        }
        Value result;
        if (arm.m_Body) {
            arm_statements(arm);
        }
        if (arm.m_Expr && !fn.ended()) {
            if (arm.m_Terminates) {
                never_arm(*arm.m_Expr);
            } else if (dest) {
                into(*arm.m_Expr, dest);
                consume(*arm.m_Expr);
            } else {
                result = expression(*arm.m_Expr);
                consume(*arm.m_Expr);
            }
        }
        if (!fn.ended()) {
            while (pending_temporaries.size() > outer_temporaries.size()) {
                guarded_drop(pending_temporaries.back());
                pending_temporaries.pop_back();
            }
            cleanup_from(scopes.size() - 1);
            incoming.emplace_back(result, fn.current());
            normal = true;
            jump(end);
        }
        scopes.pop_back();
    }
    for (const auto& [from, at] : retries) {
        begin(at);
        jump(from < arms.size() ? arms[from] : invalid);
    }
    pending_temporaries = std::move(outer_temporaries);
    if (!normal) {
        if (e.m_StatementMatch) {
            scopes.pop_back();
        }
        fn.set_ended(true);
        return {};
    }
    begin(end);
    Value result;
    if (!dest && e.m_Type.m_Name != "void") {
        result = fn.phi(ir(e.m_Type), incoming);
    }
    if (e.m_StatementMatch) {
        cleanup_from(scopes.size() - 1);
        scopes.pop_back();
    }
    return result;
}
Value Backend::match_expression(const Expr& e, const Addr& dest) {
    const auto result = matching(e, dest);
    if (e.m_StatementMatch || !e.m_Terminates) {
        return result;
    }
    if (!fn.ended() && !has_failure()) {
        fail_internal("internal error: terminating match expression fell through");
        return {};
    }
    // All arms left. Lower the rest of the enclosing expression in a block
    // with no incoming edges. Only this dead path sees the placeholder value.
    // Other paths (e.g. a short-circuit edge) can still reach their own join.
    begin(label());
    if (!dest && e.m_Type.m_Name != "void") {
        return fn.poison(ir(e.m_Type));
    }
    return {};
}
Value Backend::matching(const Expr& e, const Addr& dest) {
    // D1107: an `if` expression is a value match on its bool condition.
    if (e.m_Args[0]->m_Type.Integer() || e.m_Args[0]->m_Type.Character() ||
        e.m_Args[0]->m_Type == Type{"bool"}) {
        return matching_values(e, dest);
    }
    const bool borrowed = e.m_Args[0]->m_Type.Reference();
    const auto& type = borrowed ? *e.m_Args[0]->m_Type.m_Element : e.m_Args[0]->m_Type;
    // A struct or tuple may have only catch-all arms, with no destructuring pattern.
    if (!type.m_Traits || !type.m_Traits->m_Enumeration) {
        return matching_struct(e, dest);
    }
    const auto& enumeration = *program.m_Enumerations->at(type.m_Name);
    const auto* storage = borrowed ? nullptr : &match_slot(e, enumeration);
    // An owned scrutinee is snapshotted into its match slot; bindings copy out of that slot.
    Addr scrutinee;
    if (borrowed) {
        // A reference erases its referent's type in the IR.
        scrutinee = referent(*e.m_Args[0], enumeration.m_Type);
    } else {
        scrutinee = storage->pointer;
        into(*e.m_Args[0], scrutinee);
        consume(*e.m_Args[0]);
    }
    const bool backed = enumeration.HasBackingInt();
    auto tag = backed ? fn.load(scrutinee) : fn.load(fn.field(scrutinee, 0));
    auto end = label(), invalid = label();
    std::vector<std::string> arms(e.m_Arms.size());
    for (auto& arm_label : arms) {
        arm_label = label();
    }
    // Each variant goes to the first arm from `from` on that names it or catches all; the guard
    // of arm i failing re-dispatches from i + 1 (L8, D649). Without guards = one switch.
    auto dispatch = [&](size_t from) {
        auto otherwise = invalid;
        size_t wild = e.m_Arms.size();
        for (size_t j = from; j < e.m_Arms.size(); ++j) {
            if (e.m_Arms[j]->m_Wildcard) {
                otherwise = arms[j];
                wild = j;
                break;
            }
        }
        std::vector<std::pair<Value, std::string>> cases;
        std::set<size_t> seen;
        const auto tag_ir = tag.type;
        for (size_t j = from; j < wild; ++j) {
            if (seen.insert(e.m_Arms[j]->m_VariantIndex).second) {
                auto variant =
                    backed
                        ? WideDecimal(
                              enumeration.m_Variants.at(e.m_Arms[j]->m_VariantIndex).m_DiscriminantValue)
                        : std::to_string(e.m_Arms[j]->m_VariantIndex);
                cases.emplace_back(fn.integer(tag_ir, variant), arms[j]);
            }
        }
        fn.switch_(tag, otherwise, cases);
    };
    dispatch(0);
    std::map<size_t, std::string> retries;
    begin(invalid);
    fn.unreachable();
    auto outer_temporaries = pending_temporaries;
    if (e.m_StatementMatch) {
        scopes.emplace_back();
        for (const auto& resource : pending_temporaries) {
            scopes.back().push_back(resource);
        }
        pending_temporaries.clear();
        outer_temporaries.clear();
    }
    std::vector<std::pair<Value, std::string>> incoming;
    bool normal = false;
    for (size_t arm_index = 0; arm_index < e.m_Arms.size(); ++arm_index) {
        const auto& arm = *e.m_Arms[arm_index];
        begin(arms[arm_index]);
        if (!arm.m_FieldTests.empty()) {
            auto [retry, fresh] = retries.try_emplace(arm_index + 1);
            if (fresh) {
                retry->second = label();
            }
            const auto pass = label();
            test_match_fields(arm, scrutinee, true, pass, retry->second);
            begin(pass);
        }
        pending_temporaries = outer_temporaries;
        scopes.emplace_back();
        for (size_t i = 0; i < arm.m_Symbols.size(); ++i) {
            if (arm.m_Symbols[i] >= 0) {
                statement_local(arm.m_Symbols[i], arm.m_Types[i]);
                if (debug() && i < arm.m_Bindings.size()) {
                    debug_variable(arm.m_Bindings[i], arm.m_Span.m_Start, arm.m_Types[i],
                                   locals.at(arm.m_Symbols[i]).slot.ptr, 0);
                }
            }
        }
        if (arm.m_Wildcard) {
            if (!borrowed && enumeration.m_Type.NeedsCleanup()) {
                fn.store(fn.boolean(true), storage->flag);
                scopes.back().push_back(
                    ResourceSlot{storage->pointer, storage->flag, enumeration.m_Type});
            }
        } else if (!arm.m_PayloadPatterns.empty()) {
            for (size_t i = 0; i < arm.m_Symbols.size(); ++i) {
                const int symbol = arm.m_Symbols[i];
                if (symbol < 0) {
                    continue;
                }
                const auto& p = arm.m_FieldPaths[i];
                const Addr pointer =
                    match_field_path(fn.field(scrutinee, arm.m_VariantIndex + 1, p[0]), p, 1);
                if (borrowed) {
                    fn.store(pointer.value(types), place(symbol));
                } else {
                    transfer(place(symbol), pointer, arm.m_Types[i]);
                    if (arm.m_Types[i].NeedsCleanup()) {
                        fn.store(fn.boolean(true), locals.at(symbol).live);
                        reset_moved(symbol);
                        scopes.back().push_back(local_resource(symbol, arm.m_Types[i]));
                    }
                }
            }
            if (!borrowed) {
                for (size_t d = 0; d < arm.m_DropPaths.size(); ++d) {
                    const auto& [dpath, dty] = arm.m_DropPaths[d];
                    if (!dty.NeedsCleanup()) {
                        continue; // generic path; this instance's type needs no drop
                    }
                    auto df = fn.flag("%md" + std::to_string(arm_index) + "." + std::to_string(d));
                    fn.store(fn.boolean(true), df);
                    const Addr ptr = match_field_path(
                        fn.field(storage->pointer, arm.m_VariantIndex + 1, dpath[0]), dpath, 1);
                    scopes.back().push_back(ResourceSlot{ptr, df, dty});
                }
            }
        } else {
            const auto& fields = enumeration.m_Variants[arm.m_VariantIndex].m_Fields;
            for (size_t i = 0; i < fields.size(); ++i) {
                auto found = std::find(arm.m_FieldIndices.begin(), arm.m_FieldIndices.end(), i);
                auto binding = static_cast<size_t>(found - arm.m_FieldIndices.begin());
                if (found != arm.m_FieldIndices.end() && arm.m_Symbols[binding] >= 0) {
                    auto pointer = fn.field(scrutinee, arm.m_VariantIndex + 1, i);
                    auto symbol = arm.m_Symbols[binding];
                    if (borrowed) {
                        fn.store(pointer.value(types), place(symbol));
                    } else {
                        transfer(place(symbol), pointer, arm.m_Types[binding]);
                    }
                    if (!borrowed && fields[i].m_Type.NeedsCleanup()) {
                        fn.store(fn.boolean(true), locals.at(symbol).live);
                        reset_moved(symbol);
                        scopes.back().push_back(local_resource(symbol, fields[i].m_Type));
                    }
                } else if (!borrowed && fields[i].m_Type.NeedsCleanup()) {
                    auto pointer = fn.field(storage->pointer, arm.m_VariantIndex + 1, i);
                    const auto& flag = storage->fields[arm.m_VariantIndex][i];
                    fn.store(fn.boolean(true), flag);
                    scopes.back().push_back(ResourceSlot{pointer, flag, fields[i].m_Type});
                }
            }
        }
        if (arm.m_Guard) {
            match_guard(arm, arm_index, outer_temporaries, retries);
        }
        Value result;
        if (arm.m_Body) {
            arm_statements(arm);
        }
        if (arm.m_Expr && !fn.ended()) {
            if (arm.m_Terminates) {
                never_arm(*arm.m_Expr);
            } else if (dest) {
                into(*arm.m_Expr, dest);
                consume(*arm.m_Expr);
            } else {
                result = expression(*arm.m_Expr);
                consume(*arm.m_Expr);
            }
        }
        if (!fn.ended()) {
            while (pending_temporaries.size() > outer_temporaries.size()) {
                guarded_drop(pending_temporaries.back());
                pending_temporaries.pop_back();
            }
            cleanup_from(scopes.size() - 1);
            incoming.emplace_back(result, fn.current());
            normal = true;
            jump(end);
        }
        scopes.pop_back();
    }
    for (const auto& [from, at] : retries) {
        begin(at);
        // A guard may have run code that changed the scrutinee: dispatch on the tag it holds now.
        tag = backed ? fn.load(scrutinee) : fn.load(fn.field(scrutinee, 0));
        dispatch(from);
    }
    pending_temporaries = std::move(outer_temporaries);
    if (!normal) {
        if (e.m_StatementMatch) {
            scopes.pop_back();
        }
        fn.set_ended(true);
        return {};
    }
    begin(end);
    Value result;
    if (!dest && e.m_Type.m_Name != "void") {
        result = fn.phi(ir(e.m_Type), incoming);
    }
    if (e.m_StatementMatch) {
        cleanup_from(scopes.size() - 1);
        scopes.pop_back();
    }
    return result;
}
// L8 (D649): the arm's bindings are set up; a false guard un-owns them (their flags drop to
// false, the scrutinee slot still holds the bits: the guard cannot move, E0313) and
// re-dispatches from the next arm.
void Backend::match_guard(const MatchArm& arm, size_t arm_index,
                          const std::vector<ResourceSlot>& outer_temporaries,
                          std::map<size_t, std::string>& retries) {
    auto passed = expression(*arm.m_Guard);
    while (pending_temporaries.size() > outer_temporaries.size()) {
        guarded_drop(pending_temporaries.back());
        pending_temporaries.pop_back();
    }
    auto pass = label(), reject = label();
    fn.br(passed, pass, reject);
    begin(reject);
    for (const auto& action : scopes.back()) {
        if (!action.deferred) {
            fn.store(fn.boolean(false), action.resource.flag);
        }
    }
    auto [retry, fresh] = retries.try_emplace(arm_index + 1);
    if (fresh) {
        retry->second = label();
    }
    jump(retry->second);
    begin(pass);
}
} // namespace Agni::lowering
