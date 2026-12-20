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
    MatchSlot storage{statement_slot(enumeration.type), fn.flag(name + ".live"), {}};
    for (size_t v = 0; v < enumeration.variants.size(); ++v) {
        std::vector<Addr> flags;
        for (size_t f = 0; f < enumeration.variants[v].fields.size(); ++f) {
            // Only a field that needs cleanup gets a flag; the others are never read.
            if (enumeration.variants[v].fields[f].type.needs_cleanup()) {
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
    if (!arm.expr) {
        statement(*arm.body);
    } else {
        for (const auto& inner : arm.body->statements) {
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
    const auto& type = e.args[0]->type;
    auto value = expression(*e.args[0]);
    consume(*e.args[0]);
    const auto width = ir(type);
    auto end = label(), invalid = label();
    std::vector<std::string> arms;
    auto fallback = invalid;
    for (const auto& arm : e.arms) {
        arms.push_back(label());
        if (arm->wildcard) {
            fallback = arms.back();
        }
    }
    const bool guarded =
        std::any_of(e.arms.begin(), e.arms.end(), [](const auto& arm) { return !!arm->guard; });
    auto inside = [&](const MatchArm::ValuePattern& pattern) {
        const Wide low = *pattern.low->constant;
        if (pattern.last() == low) {
            return fn.icmp(Pred::Eq, value, fn.integer(width, WideDecimal(low)));
        }
        auto offset = fn.binary(BinOp::Sub, value, fn.integer(width, WideDecimal(low)));
        return fn.icmp(Pred::Ule, offset, fn.integer(width, WideDecimal(pattern.last() - low)));
    };
    // L8 (D649): with a guard, arms test in source order from `from` (a false guard of arm i
    // re-dispatches from i + 1); guard-free matches keep the one switch + range tests.
    auto ordered = [&](size_t from) {
        for (size_t j = from; j < e.arms.size(); ++j) {
            if (e.arms[j]->wildcard) {
                jump(arms[j]);
                return;
            }
            for (const auto& pattern : e.arms[j]->values) {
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
        for (size_t i = 0; i < e.arms.size(); ++i) {
            for (const auto& pattern : e.arms[i]->values) {
                if (pattern.last() != *pattern.low->constant) {
                    ranges.emplace_back(&pattern, i);
                } else {
                    cases.emplace_back(fn.integer(width, WideDecimal(*pattern.low->constant)), arms[i]);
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
    if (e.statement_match) {
        scopes.emplace_back();
        for (const auto& resource : pending_temporaries) {
            scopes.back().push_back(resource);
        }
        pending_temporaries.clear();
        outer_temporaries.clear();
    }
    std::vector<std::pair<Value, std::string>> incoming;
    bool normal = false;
    for (size_t arm_index = 0; arm_index < e.arms.size(); ++arm_index) {
        const auto& arm = *e.arms[arm_index];
        begin(arms[arm_index]);
        pending_temporaries = outer_temporaries;
        scopes.emplace_back();
        if (arm.guard) {
            match_guard(arm, arm_index, outer_temporaries, retries);
        }
        Value result;
        if (arm.body) {
            arm_statements(arm);
        }
        if (arm.expr && !fn.ended()) {
            if (arm.terminates) {
                never_arm(*arm.expr);
            } else if (dest) {
                into(*arm.expr, dest);
                consume(*arm.expr);
            } else {
                result = expression(*arm.expr);
                consume(*arm.expr);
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
        if (e.statement_match) {
            scopes.pop_back();
        }
        fn.set_ended(true);
        return {};
    }
    begin(end);
    Value result;
    if (!dest && e.type.name != "void") {
        result = fn.phi(ir(e.type), incoming);
    }
    if (e.statement_match) {
        cleanup_from(scopes.size() - 1);
        scopes.pop_back();
    }
    return result;
}
Addr Backend::match_field_path(Addr base, const std::vector<size_t>& path, size_t from) {
    for (size_t i = from; i < path.size(); ++i) {
        if ((path[i] & MatchArm::match_variant_step) != 0 && i + 1 < path.size()) {
            // A nested variant pattern: payload field path[i + 1] of variant v.
            const size_t variant = path[i] & ~MatchArm::match_variant_step;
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
    if (arm.field_tests.empty()) {
        jump(pass_label);
        return;
    }
    for (size_t t = 0; t < arm.field_tests.size(); ++t) {
        const auto& ft = arm.field_tests[t];
        const Addr field_addr =
            variant_payload
                ? match_field_path(fn.field(base, arm.variant_index + 1, ft.path[0]), ft.path, 1)
                : match_field_path(base, ft.path, 0);
        const Enumeration* tag_enum = nullptr;
        if (ft.is_tag && ft.type.form == Type::Named && program.enumerations) {
            if (const auto en = program.enumerations->find(ft.type.name);
                en != program.enumerations->end() && en->second->has_backing_int()) {
                tag_enum = en->second;
            }
        }
        const Value val = fn.load((ft.is_tag && !tag_enum) ? fn.field(field_addr, 0) : field_addr);
        const std::string next_test = t + 1 < arm.field_tests.size() ? label() : pass_label;
        if (ft.is_tag) {
            const std::string tag_str =
                tag_enum ? WideDecimal(tag_enum->variants.at(ft.tag).discriminant_value)
                         : std::to_string(ft.tag);
            const Value eq = fn.icmp(Pred::Eq, val, fn.integer(val.type, tag_str));
            fn.br(eq, next_test, fail_label);
        } else if (ft.is_bool) {
            const Value eq = fn.icmp(Pred::Eq, val, fn.integer(val.type, ft.bool_val ? "1" : "0"));
            fn.br(eq, next_test, fail_label);
        } else {
            const auto width = val.type;
            for (size_t v = 0; v < ft.ranges.size(); ++v) {
                const auto& r = ft.ranges[v];
                Value cond;
                if (r.high == r.low) {
                    cond = fn.icmp(Pred::Eq, val, fn.integer(width, WideDecimal(r.low)));
                } else {
                    const Value off = fn.binary(BinOp::Sub, val, fn.integer(width, WideDecimal(r.low)));
                    cond = fn.icmp(Pred::Ule, off, fn.integer(width, WideDecimal(r.high - r.low)));
                }
                const std::string alt_fail = v + 1 < ft.ranges.size() ? label() : fail_label;
                fn.br(cond, next_test, alt_fail);
                if (v + 1 < ft.ranges.size()) {
                    begin(alt_fail);
                }
            }
        }
        if (t + 1 < arm.field_tests.size()) {
            begin(next_test);
        }
    }
}
Value Backend::matching_struct(const Expr& e, const Addr& dest) {
    const bool borrowed = e.args[0]->type.reference();
    const auto& type = borrowed ? *e.args[0]->type.element : e.args[0]->type;
    Addr scrutinee;
    if (borrowed) {
        scrutinee = referent(*e.args[0], type);
    } else {
        scrutinee = statement_slot(type);
        into(*e.args[0], scrutinee);
        consume(*e.args[0]);
    }
    auto end = label(), invalid = label();
    // Nested struct matches need distinct drop flags. Only enum matches allocate a MatchSlot.
    const std::string match_id = "%sm." + end;
    std::vector<std::string> arms(e.arms.size());
    for (auto& arm_label : arms) {
        arm_label = label();
    }
    jump(e.arms.empty() ? invalid : arms[0]);
    begin(invalid);
    fn.unreachable();
    auto outer_temporaries = pending_temporaries;
    if (e.statement_match) {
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
    for (size_t arm_index = 0; arm_index < e.arms.size(); ++arm_index) {
        const auto& arm = *e.arms[arm_index];
        begin(arms[arm_index]);
        if (!arm.field_tests.empty()) {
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
        for (size_t i = 0; i < arm.symbols.size(); ++i) {
            if (arm.symbols[i] >= 0) {
                statement_local(arm.symbols[i], arm.types[i]);
                if (debug() && i < arm.bindings.size()) {
                    debug_variable(arm.bindings[i], arm.span.m_Start, arm.types[i],
                                   locals.at(arm.symbols[i]).slot.ptr, 0);
                }
            }
        }
        if (arm.wildcard) {
            if (!borrowed && type.needs_cleanup()) {
                auto wf = fn.flag(match_id + ".w" + std::to_string(arm_index));
                fn.store(fn.boolean(true), wf);
                scopes.back().push_back(ResourceSlot{scrutinee, wf, type});
            }
        } else {
            for (size_t i = 0; i < arm.symbols.size(); ++i) {
                const int symbol = arm.symbols[i];
                if (symbol < 0) {
                    continue;
                }
                const Addr ptr = match_field_path(scrutinee, arm.field_paths[i]);
                if (borrowed) {
                    fn.store(ptr.value(types), place(symbol));
                } else {
                    transfer(place(symbol), ptr, arm.types[i]);
                    if (arm.types[i].needs_cleanup()) {
                        fn.store(fn.boolean(true), locals.at(symbol).live);
                        reset_moved(symbol);
                        scopes.back().push_back(local_resource(symbol, arm.types[i]));
                    }
                }
            }
            if (!borrowed) {
                for (size_t d = 0; d < arm.drop_paths.size(); ++d) {
                    const auto& [dpath, dty] = arm.drop_paths[d];
                    if (!dty.needs_cleanup()) {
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
        if (arm.guard) {
            match_guard(arm, arm_index, outer_temporaries, retries);
        }
        Value result;
        if (arm.body) {
            arm_statements(arm);
        }
        if (arm.expr && !fn.ended()) {
            if (arm.terminates) {
                never_arm(*arm.expr);
            } else if (dest) {
                into(*arm.expr, dest);
                consume(*arm.expr);
            } else {
                result = expression(*arm.expr);
                consume(*arm.expr);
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
        if (e.statement_match) {
            scopes.pop_back();
        }
        fn.set_ended(true);
        return {};
    }
    begin(end);
    Value result;
    if (!dest && e.type.name != "void") {
        result = fn.phi(ir(e.type), incoming);
    }
    if (e.statement_match) {
        cleanup_from(scopes.size() - 1);
        scopes.pop_back();
    }
    return result;
}
Value Backend::match_expression(const Expr& e, const Addr& dest) {
    const auto result = matching(e, dest);
    if (e.statement_match || !e.terminates) {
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
    if (!dest && e.type.name != "void") {
        return fn.poison(ir(e.type));
    }
    return {};
}
Value Backend::matching(const Expr& e, const Addr& dest) {
    // D1107: an `if` expression is a value match on its bool condition.
    if (e.args[0]->type.integer() || e.args[0]->type.character() ||
        e.args[0]->type == Type{"bool"}) {
        return matching_values(e, dest);
    }
    const bool borrowed = e.args[0]->type.reference();
    const auto& type = borrowed ? *e.args[0]->type.element : e.args[0]->type;
    // A struct or tuple may have only catch-all arms, with no destructuring pattern.
    if (!type.traits || !type.traits->enumeration) {
        return matching_struct(e, dest);
    }
    const auto& enumeration = *program.enumerations->at(type.name);
    const auto* storage = borrowed ? nullptr : &match_slot(e, enumeration);
    // An owned scrutinee is snapshotted into its match slot; bindings copy out of that slot.
    Addr scrutinee;
    if (borrowed) {
        // A reference erases its referent's type in the IR.
        scrutinee = referent(*e.args[0], enumeration.type);
    } else {
        scrutinee = storage->pointer;
        into(*e.args[0], scrutinee);
        consume(*e.args[0]);
    }
    const bool backed = enumeration.has_backing_int();
    auto tag = backed ? fn.load(scrutinee) : fn.load(fn.field(scrutinee, 0));
    auto end = label(), invalid = label();
    std::vector<std::string> arms(e.arms.size());
    for (auto& arm_label : arms) {
        arm_label = label();
    }
    // Each variant goes to the first arm from `from` on that names it or catches all; the guard
    // of arm i failing re-dispatches from i + 1 (L8, D649). Without guards = one switch.
    auto dispatch = [&](size_t from) {
        auto otherwise = invalid;
        size_t wild = e.arms.size();
        for (size_t j = from; j < e.arms.size(); ++j) {
            if (e.arms[j]->wildcard) {
                otherwise = arms[j];
                wild = j;
                break;
            }
        }
        std::vector<std::pair<Value, std::string>> cases;
        std::set<size_t> seen;
        const auto tag_ir = tag.type;
        for (size_t j = from; j < wild; ++j) {
            if (seen.insert(e.arms[j]->variant_index).second) {
                auto variant =
                    backed
                        ? WideDecimal(
                              enumeration.variants.at(e.arms[j]->variant_index).discriminant_value)
                        : std::to_string(e.arms[j]->variant_index);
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
    if (e.statement_match) {
        scopes.emplace_back();
        for (const auto& resource : pending_temporaries) {
            scopes.back().push_back(resource);
        }
        pending_temporaries.clear();
        outer_temporaries.clear();
    }
    std::vector<std::pair<Value, std::string>> incoming;
    bool normal = false;
    for (size_t arm_index = 0; arm_index < e.arms.size(); ++arm_index) {
        const auto& arm = *e.arms[arm_index];
        begin(arms[arm_index]);
        if (!arm.field_tests.empty()) {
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
        for (size_t i = 0; i < arm.symbols.size(); ++i) {
            if (arm.symbols[i] >= 0) {
                statement_local(arm.symbols[i], arm.types[i]);
                if (debug() && i < arm.bindings.size()) {
                    debug_variable(arm.bindings[i], arm.span.m_Start, arm.types[i],
                                   locals.at(arm.symbols[i]).slot.ptr, 0);
                }
            }
        }
        if (arm.wildcard) {
            if (!borrowed && enumeration.type.needs_cleanup()) {
                fn.store(fn.boolean(true), storage->flag);
                scopes.back().push_back(
                    ResourceSlot{storage->pointer, storage->flag, enumeration.type});
            }
        } else if (!arm.payload_patterns.empty()) {
            for (size_t i = 0; i < arm.symbols.size(); ++i) {
                const int symbol = arm.symbols[i];
                if (symbol < 0) {
                    continue;
                }
                const auto& p = arm.field_paths[i];
                const Addr pointer =
                    match_field_path(fn.field(scrutinee, arm.variant_index + 1, p[0]), p, 1);
                if (borrowed) {
                    fn.store(pointer.value(types), place(symbol));
                } else {
                    transfer(place(symbol), pointer, arm.types[i]);
                    if (arm.types[i].needs_cleanup()) {
                        fn.store(fn.boolean(true), locals.at(symbol).live);
                        reset_moved(symbol);
                        scopes.back().push_back(local_resource(symbol, arm.types[i]));
                    }
                }
            }
            if (!borrowed) {
                for (size_t d = 0; d < arm.drop_paths.size(); ++d) {
                    const auto& [dpath, dty] = arm.drop_paths[d];
                    if (!dty.needs_cleanup()) {
                        continue; // generic path; this instance's type needs no drop
                    }
                    auto df = fn.flag("%md" + std::to_string(arm_index) + "." + std::to_string(d));
                    fn.store(fn.boolean(true), df);
                    const Addr ptr = match_field_path(
                        fn.field(storage->pointer, arm.variant_index + 1, dpath[0]), dpath, 1);
                    scopes.back().push_back(ResourceSlot{ptr, df, dty});
                }
            }
        } else {
            const auto& fields = enumeration.variants[arm.variant_index].fields;
            for (size_t i = 0; i < fields.size(); ++i) {
                auto found = std::find(arm.field_indices.begin(), arm.field_indices.end(), i);
                auto binding = static_cast<size_t>(found - arm.field_indices.begin());
                if (found != arm.field_indices.end() && arm.symbols[binding] >= 0) {
                    auto pointer = fn.field(scrutinee, arm.variant_index + 1, i);
                    auto symbol = arm.symbols[binding];
                    if (borrowed) {
                        fn.store(pointer.value(types), place(symbol));
                    } else {
                        transfer(place(symbol), pointer, arm.types[binding]);
                    }
                    if (!borrowed && fields[i].type.needs_cleanup()) {
                        fn.store(fn.boolean(true), locals.at(symbol).live);
                        reset_moved(symbol);
                        scopes.back().push_back(local_resource(symbol, fields[i].type));
                    }
                } else if (!borrowed && fields[i].type.needs_cleanup()) {
                    auto pointer = fn.field(storage->pointer, arm.variant_index + 1, i);
                    const auto& flag = storage->fields[arm.variant_index][i];
                    fn.store(fn.boolean(true), flag);
                    scopes.back().push_back(ResourceSlot{pointer, flag, fields[i].type});
                }
            }
        }
        if (arm.guard) {
            match_guard(arm, arm_index, outer_temporaries, retries);
        }
        Value result;
        if (arm.body) {
            arm_statements(arm);
        }
        if (arm.expr && !fn.ended()) {
            if (arm.terminates) {
                never_arm(*arm.expr);
            } else if (dest) {
                into(*arm.expr, dest);
                consume(*arm.expr);
            } else {
                result = expression(*arm.expr);
                consume(*arm.expr);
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
        if (e.statement_match) {
            scopes.pop_back();
        }
        fn.set_ended(true);
        return {};
    }
    begin(end);
    Value result;
    if (!dest && e.type.name != "void") {
        result = fn.phi(ir(e.type), incoming);
    }
    if (e.statement_match) {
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
    auto passed = expression(*arm.guard);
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
