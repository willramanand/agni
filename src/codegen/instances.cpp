// R4c c4 slice 1 (D116, D117): monomorphization. Each generic fn call a CGU's functions make
// (directly or through other instances) becomes an instance: a clone of the generic fn's checked
// body with every Type::Parameter substituted (D115: never re-checked), linked under its mangled
// name (instance_link_name). partition() places each instance in every CGU that uses it
// (`linkonce_odr hidden` + comdat at O0, `internal` in the O2 whole-program CGU) and records the
// providing units, whose source the CGU's cache key folds (cache/cgu_keys.cc cgu_keys).
#include "codegen/instances.hpp"

#include "associated_projection.hpp"
#include "base/concurrency/worker_limits.h"
#include "base/concurrency/worker_pool.h"
#include "base/depth_limits.h"
#include "base/digest.h"
#include "base/string_hash.h"
#include "cache/instance_verdict.h"
#include "cache/partition_memo.h"
#include "const_eval.hpp"
#include "diagnostic_rules.hpp"
#include "diagnostics/recovery.h"
#include "hash.hpp"
#include "ir/data_layout.h"
#include "language/builtin_roles.h"
#include "language/lang_items.h"
#include "model/annotation.h"
#include "model/arena.h"
#include "model/ast.h"
#include "model/borrow_traits.h"
#include "model/declarations.h"
#include "model/display.h"
#include "model/function.h"
#include "model/generic_param.h"
#include "model/link_name.h"
#include "model/program.h"
#include "model/statement_queries.h"
#include "model/storage_layout.h"
#include "model/store_plan.h"
#include "model/type.h"
#include "model/type_encoding.h"
#include "model/type_name.h"
#include "model/unit.h"
#include "model/wide_constant.h"
#include "partition/instance_queries.h"
#include "partition/instance_recheck.h"
#include "partition/instance_walk.h"
#include "partition/instantiator.h"
#include "partition/verdict_inputs.h"
#include "partition/verdict_dependencies.h"
#include "platform/environment.h"
#include "sema/associated_types.h"
#include "sema/instance_types.h"
#include "sema/receiver_view.h"
#include "sema/reflection.h"
#include "sema/substitution.h"
#include "source/source_file.h"
#include "source/span.h"
#include "cache/summary.h"
#include "support/fingerprint.h"
#include "work_counts.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace crux {
namespace {
InstanceCounters CurrentInstanceCounters() {
    return active_work ? InstanceCounters{&active_work->user, &active_work->standard}
                       : InstanceCounters{};
}

// PF1.a (P-008): the nominal types `t` names, so a CGU's key folds their transitive layout (a
// private struct in `ArrayList<S>` changes the clone's code).
void named_types(const Type& t, std::set<std::string>& out) {
    if (t.form == Type::Named) {
        out.insert(t.name.str());
    }
    if (t.element) {
        named_types(*t.element, out);
    }
    if (t.error) {
        named_types(*t.error, out);
    }
    if (t.params) {
        for (const auto& p : *t.params) {
            named_types(p, out);
        }
    }
}
// Phase 3A: deterministic ordering & deduplication for per-function generic providers.
void sort_unique_generic_providers(std::vector<std::pair<size_t, const Function*>>& list) {
    std::sort(list.begin(), list.end(), [](const auto& a, const auto& b) {
        if (a.first != b.first) {
            return a.first < b.first;
        }
        return a.second->link_name < b.second->link_name;
    });
    list.erase(std::unique(list.begin(), list.end(),
                           [](const auto& a, const auto& b) {
                               return a.first == b.first &&
                                      a.second->link_name == b.second->link_name;
                           }),
               list.end());
}
// P2 b7 (D-P2.52): the instances one owner CGU holds before the shard count doubles.
constexpr size_t instances_per_bucket = 128;
// Phase 7B: finer-grained `-O2` sharding for user-dependent `<instances>` CGUs so editing one
// user type or function only re-optimizes a small shard instead of 128+ functions.
constexpr size_t o2_user_instances_per_bucket = 32;

// Phase 7B: identifies generic instances that depend 100% strictly on `shipped_std` units and
// built-in primitives (zero user types, functions, constants, statics, closures, or interfaces).
// Pure-std instances are partitioned into canonical `<std-instances>` CGUs eligible for
// cross-project `AGNI_STD_CACHE` sharing and immune to user-code edits.
std::vector<bool> classify_pure_std_instances(const Program& program,
                                              const Instantiator& instantiator,
                                              const Partition& result) {
    const size_t count = result.instances.size();
    std::vector<bool> pure(count, false);
    if (count == 0) {
        return pure;
    }
    auto is_std_unit = [&](size_t u) -> bool {
        return u != 0 && u < program.units.size() && program.units[u]->shipped_std;
    };
    bool any_std_unit = false;
    for (size_t u = 1; u < program.units.size(); ++u) {
        if (program.units[u]->shipped_std) {
            any_std_unit = true;
            break;
        }
    }
    if (!any_std_unit) {
        return pure;
    }

    std::unordered_set<const Structure*> std_structs;
    std::unordered_set<const Enumeration*> std_enums;
    std::unordered_set<const Interface*> std_ifaces;
    std::unordered_set<std::string, StringHash, std::equal_to<>> std_iface_names;
    std::unordered_map<std::string_view, size_t> const_units;
    std::unordered_map<std::string_view, size_t> static_units;
    std::unordered_map<std::string_view, size_t> foreign_global_units;
    std::unordered_map<std::string_view, size_t> instance_by_link;
    instance_by_link.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        instance_by_link.emplace(result.instances[i]->link_name, i);
    }
    for (size_t u = 0; u < program.units.size(); ++u) {
        const auto& mod = program.units[u]->module;
        if (is_std_unit(u)) {
            for (const auto& s : mod.structures) {
                std_structs.insert(&s);
            }
            for (const auto& en : mod.enumerations) {
                std_enums.insert(&en);
            }
            for (const auto& iface : mod.interfaces) {
                std_ifaces.insert(&iface);
                std_iface_names.insert(
                    iface.module_name.empty() ? iface.name : iface.module_name + "." + iface.name);
            }
        }
        for (const auto& c : mod.constants) {
            const_units.emplace(c.link_name, u);
        }
        for (const auto& g : mod.globals) {
            if (g.is_static) {
                static_units.emplace(g.link_name, u);
            }
            if (g.c_extern) {
                foreign_global_units.emplace(g.link_name.empty() ? g.name : g.link_name, u);
            }
        }
    }

    // 0 = in-progress (cycle guard), 1 = non-std, 2 = pure-std
    std::unordered_map<std::string, uint8_t, StringHash, std::equal_to<>> type_memo;
    auto is_pure_type = [&](const auto& self, const Type& t) -> bool {
        if (t.form == Type::Parameter) {
            return false;
        }
        if (t.element && !self(self, *t.element)) {
            return false;
        }
        if (t.error && !self(self, *t.error)) {
            return false;
        }
        if (t.params) {
            for (const auto& p : *t.params) {
                if (!self(self, p)) {
                    return false;
                }
            }
        }
        if (t.args) {
            for (const auto& a : *t.args) {
                if (!a.value && !self(self, a.type)) {
                    return false;
                }
            }
        }
        if (t.form == Type::Interface) {
            if (t.fn_interface()) {
                // `Fn` / `FnMut` / `FnOnce` — element and params were already checked above.
                return true;
            }
            return std_iface_names.contains(t.name.str());
        }
        if (t.form != Type::Named) {
            return true;
        }
        const std::string_view name = t.name.str();
        if (name == "void" || name == "bool" || name == "char" || name == "never" ||
            name == "f16" || name == "bf16" || name == "f32" || name == "f64" || t.bits() != 0 ||
            t.simd()) {
            return true;
        }
        if (const auto it = type_memo.find(name); it != type_memo.end()) {
            return it->second != 1;
        }
        // Hold a reference to the mapped value (stable across unordered_map rehashes during
        // recursive `self(...)` calls; iterators are NOT).
        uint8_t& state = type_memo.emplace(std::string(name), uint8_t{0}).first->second;
        bool ok = false;
        if (program.structures) {
            if (const auto s_it = program.structures->find(t.name.str());
                s_it != program.structures->end()) {
                const Structure* s = s_it->second;
                ok = !s->poisoned && !s->placeholder;
                if (ok) {
                    if (s->tuple) {
                        // Structural tuple: pure iff every field is pure.
                    } else if (s->closure != nullptr) {
                        const auto u = instantiator.MaybeUnitOf(s->closure);
                        ok = u && is_std_unit(*u);
                    } else if (s->instance_of != nullptr) {
                        ok = std_structs.contains(s->instance_of);
                        for (const auto& arg : s->instance_args) {
                            if (!ok) {
                                break;
                            }
                            ok = self(self, arg);
                        }
                    } else if (s->async_fn != nullptr) {
                        ok = s->generic_unit != nullptr && s->generic_unit->shipped_std &&
                             !program.units.empty() && s->generic_unit != program.units[0].get();
                    } else {
                        ok = std_structs.contains(s);
                    }
                }
                if (ok && s->destructor) {
                    const auto u = instantiator.MaybeUnitOf(s->destructor);
                    ok = u && is_std_unit(*u);
                }
                if (ok) {
                    for (const auto& field : s->fields) {
                        if (!self(self, field.type)) {
                            ok = false;
                            break;
                        }
                    }
                }
                state = ok ? 2 : 1;
                return ok;
            }
        }
        if (program.enumerations) {
            if (const auto e_it = program.enumerations->find(t.name.str());
                e_it != program.enumerations->end()) {
                const Enumeration* en = e_it->second;
                ok = !en->poisoned && !en->placeholder;
                if (ok) {
                    if (en->instance_of != nullptr) {
                        ok = std_enums.contains(en->instance_of);
                        for (const auto& arg : en->instance_args) {
                            if (!ok) {
                                break;
                            }
                            ok = self(self, arg);
                        }
                    } else if (en->module_name.empty()) {
                        // Structural Result shape: pure iff every payload is pure.
                    } else {
                        ok = std_enums.contains(en);
                    }
                }
                if (ok && en->repr_type) {
                    ok = self(self, *en->repr_type);
                }
                if (ok && en->destructor) {
                    const auto u = instantiator.MaybeUnitOf(en->destructor);
                    ok = u && is_std_unit(*u);
                }
                if (ok) {
                    for (const auto& variant : en->variants) {
                        for (const auto& field : variant.fields) {
                            if (!self(self, field.type)) {
                                ok = false;
                                break;
                            }
                        }
                        if (!ok) {
                            break;
                        }
                    }
                }
                state = ok ? 2 : 1;
                return ok;
            }
        }
        if (std_iface_names.contains(name)) {
            state = 2;
            return true;
        }
        state = 1;
        return false;
    };

    std::vector<std::vector<size_t>> extra_edges(count);
    for (size_t i = 0; i < count; ++i) {
        if (!is_std_unit(result.instance_units[i]) || i >= instantiator.templates_.size() ||
            !instantiator.templates_[i]) {
            continue;
        }
        bool ok = true;
        for (const size_t cu : instantiator.callee_units_[i]) {
            if (!is_std_unit(cu)) {
                ok = false;
                break;
            }
        }
        if (ok && i < instantiator.args_of_.size()) {
            for (const auto& arg : instantiator.args_of_[i]) {
                if (!is_pure_type(is_pure_type, arg)) {
                    ok = false;
                    break;
                }
            }
        }
        const Function& f = *result.instances[i];
        if (ok && !is_pure_type(is_pure_type, f.result)) {
            ok = false;
        }
        if (ok) {
            for (const auto& p : f.parameters) {
                if (!is_pure_type(is_pure_type, p.type)) {
                    ok = false;
                    break;
                }
            }
        }
        if (ok && f.async_op && !is_pure_type(is_pure_type, f.async_op->type)) {
            ok = false;
        }
        if (ok && f.body) {
            struct BodyCheck {
                bool& ok;
                const decltype(is_pure_type)& check_type;
                const decltype(is_std_unit)& check_unit;
                const Instantiator& inst;
                const std::unordered_set<const Interface*>& std_ifaces;
                const std::unordered_map<std::string_view, size_t>& const_units;
                const std::unordered_map<std::string_view, size_t>& static_units;
                const std::unordered_map<std::string_view, size_t>& foreign_global_units;
                const std::unordered_map<std::string_view, size_t>& instance_by_link;
                std::vector<size_t>& edges;

                void operator()(const Stmt& st) const {
                    if (!ok) {
                        return;
                    }
                    if (!check_type(check_type, st.type)) {
                        ok = false;
                        return;
                    }
                    if (st.annotation && !check_type(check_type, *st.annotation)) {
                        ok = false;
                        return;
                    }
                    if (st.destructure && !check_type(check_type, st.destructure->type)) {
                        ok = false;
                        return;
                    }
                }
                void operator()(const Expr& e) const {
                    if (!ok) {
                        return;
                    }
                    if (!check_type(check_type, e.type)) {
                        ok = false;
                        return;
                    }
                    if ((e.kind == Expr::Cast || e.kind == Expr::PointerMethod) &&
                        (e.cast_type->form != Type::Named || !e.cast_type->name.empty()) &&
                        !check_type(check_type, e.cast_type)) {
                        ok = false;
                        return;
                    }
                    if (e.dyn_interface && !std_ifaces.contains(e.dyn_interface)) {
                        ok = false;
                        return;
                    }
                    if (e.instance_call && e.instance_call->generic) {
                        const auto u = inst.MaybeUnitOf(e.instance_call->generic);
                        if (!u || !check_unit(*u)) {
                            ok = false;
                            return;
                        }
                        for (const auto& arg : e.instance_call->args) {
                            if (!check_type(check_type, arg)) {
                                ok = false;
                                return;
                            }
                        }
                    }
                    if (e.dyn_slot_calls) {
                        for (const auto& call : *e.dyn_slot_calls) {
                            if (!call || !call->generic) {
                                continue;
                            }
                            const auto u = inst.MaybeUnitOf(call->generic);
                            if (!u || !check_unit(*u)) {
                                ok = false;
                                return;
                            }
                            for (const auto& arg : call->args) {
                                if (!check_type(check_type, arg)) {
                                    ok = false;
                                    return;
                                }
                            }
                        }
                    }
                    // On `Expr::PointerMethod`, `link_name` carries payload text (assert message,
                    // atomic orderings, caller fn display name) rather than a symbol, except for
                    // reflection/annotation queries. On interface coercion (`Expr::Cast` with
                    // `dyn_interface` or `crux_vt$` prefix), `link_name` is the vtable symbol
                    // whose concrete type, interface, and slot calls are checked above; we also
                    // verify every non-empty vtable slot symbol in `e.field_names`.
                    const bool is_vtable_cast =
                        e.kind == Expr::Cast &&
                        (e.dyn_interface != nullptr || e.link_name.starts_with("crux_vt$"));
                    if (is_vtable_cast) {
                        for (const auto& slot : e.field_names) {
                            if (slot.empty()) {
                                continue;
                            }
                            if (const auto u = inst.MaybeUnitOfLink(slot)) {
                                if (!check_unit(*u)) {
                                    ok = false;
                                    return;
                                }
                            } else if (const auto it = instance_by_link.find(slot);
                                       it != instance_by_link.end()) {
                                edges.push_back(it->second);
                            } else {
                                ok = false;
                                return;
                            }
                        }
                    }
                    const bool skip_link_name =
                        is_vtable_cast || (e.kind == Expr::PointerMethod &&
                                           (e.text == "assert" || e.text.starts_with("atomic.") ||
                                            e.text == "caller_location"));
                    if (!skip_link_name && !e.link_name.empty()) {
                        if (const auto u = inst.MaybeUnitOfLink(e.link_name)) {
                            if (!check_unit(*u)) {
                                ok = false;
                                return;
                            }
                        } else if (const auto it = instance_by_link.find(e.link_name);
                                   it != instance_by_link.end()) {
                            edges.push_back(it->second);
                        } else if (const auto c_it = const_units.find(e.link_name);
                                   c_it != const_units.end()) {
                            if (!check_unit(c_it->second)) {
                                ok = false;
                                return;
                            }
                        } else if (const auto s_it = static_units.find(e.link_name);
                                   s_it != static_units.end()) {
                            if (!check_unit(s_it->second)) {
                                ok = false;
                                return;
                            }
                        } else if (const auto f_it = foreign_global_units.find(e.link_name);
                                   f_it != foreign_global_units.end()) {
                            if (!check_unit(f_it->second)) {
                                ok = false;
                                return;
                            }
                        } else if (!e.link_name.starts_with("crux_rt_") &&
                                   !e.link_name.starts_with("crux_math_") &&
                                   !e.link_name.starts_with("crux_cpu_") &&
                                   !e.link_name.starts_with("crux_try_") &&
                                   e.link_name != "crux_panic" && e.link_name != "crux_allocate" &&
                                   e.link_name != "crux_deallocate" &&
                                   e.link_name != "crux_note_drop") {
                            // Unrecognized external symbol: fail closed.
                            ok = false;
                            return;
                        }
                    }
                }
            } checker{
                ok,          is_pure_type, is_std_unit,          instantiator,     std_ifaces,
                const_units, static_units, foreign_global_units, instance_by_link, extra_edges[i]};
            WalkStmt(*f.body, checker);
        }
        pure[i] = ok;
    }

    // Propagate non-std taint transitively across instance call edges until fixed point.
    for (bool changed = true; changed;) {
        changed = false;
        for (size_t i = 0; i < count; ++i) {
            if (!pure[i]) {
                continue;
            }
            for (const size_t callee : instantiator.callees_[i]) {
                if (callee >= count || !pure[callee]) {
                    pure[i] = false;
                    changed = true;
                    break;
                }
            }
            if (!pure[i]) {
                continue;
            }
            for (const size_t callee : extra_edges[i]) {
                if (callee >= count || !pure[callee]) {
                    pure[i] = false;
                    changed = true;
                    break;
                }
            }
        }
    }
    return pure;
}

void emit_instance_shard(const Instantiator& instantiator, Partition& result,
                         std::vector<size_t>& members, size_t bucket, size_t buckets,
                         bool std_shard) {
    std::sort(members.begin(), members.end(), [&](size_t a, size_t b) {
        return result.instances[a]->link_name < result.instances[b]->link_name;
    });
    Cgu cgu;
    cgu.bucket = bucket;
    cgu.buckets = buckets;
    cgu.instances = true;
    cgu.std_instances = std_shard;
    std::set<size_t> providers;
    std::set<std::string> layout_types;
    for (size_t i : members) {
        cgu.fns.push_back({result.instance_units[i], result.instances[i].get()});
        providers.insert(result.instance_units[i]);
        if (i < instantiator.templates_.size() && instantiator.templates_[i]) {
            cgu.generic_providers.emplace_back(result.instance_units[i],
                                               instantiator.templates_[i]);
        }
        providers.insert(instantiator.callee_units_[i].begin(),
                         instantiator.callee_units_[i].end());
        for (const auto& argument : instantiator.args_of_[i]) {
            named_types(argument, layout_types);
        }
    }
    sort_unique_generic_providers(cgu.generic_providers);
    // The lowest declaring unit names the shard (metadata, the key's own-unit input); every
    // other declaring or callee unit is a provider, so any of their edits rebuilds it.
    cgu.unit = result.instance_units[members.front()];
    for (size_t i : members) {
        cgu.unit = std::min(cgu.unit, result.instance_units[i]);
    }
    providers.erase(cgu.unit);
    cgu.providers.assign(providers.begin(), providers.end());
    cgu.layout_types.assign(layout_types.begin(), layout_types.end());
    result.instances_placed += members.size();
    result.cgus.push_back(std::move(cgu));
}

// P2 b7 (D-P2.49) + Phase 7B: the instance CGUs, appended after the unit CGUs.
// 1. Pure `shipped_std` instances are grouped canonically by `(declaring_module, type_args)` into
//    dedicated `<std-instances>` CGUs eligible for global `AGNI_STD_CACHE` sharing across
//    unrelated projects and completely isolated from user-code edits.
// 2. Remaining (user-dependent) instances are placed in shard `fnv(link_name) % B` of the
//    user instances (`B * per_bucket >= count`, with finer `-O2` sharding of 32/bucket vs 128 at
//    O0/O1 so `-O2` edits re-optimize only the tiny affected shard).
void own_instances(const Program& program, const Instantiator& instantiator, Partition& result) {
    const size_t count = result.instances.size();
    if (count == 0) {
        return;
    }
    const std::vector<bool> pure_std = classify_pure_std_instances(program, instantiator, result);
    std::map<std::string, std::vector<size_t>> std_groups;
    std::vector<size_t> user_indices;
    user_indices.reserve(count);
    auto owner_type_key = [](const Function* t) -> std::string {
        if (!t) {
            return {};
        }
        std::string_view raw;
        if (!t->destructor_target.empty()) {
            raw = t->destructor_target;
        } else if (t->method_type && !t->method_type->name.empty()) {
            raw = t->method_type->name.str();
        } else {
            raw = t->name;
            if (const auto dot = raw.find('.'); dot != std::string_view::npos) {
                raw = raw.substr(0, dot);
            }
        }
        if (const auto lt = raw.find('<'); lt != std::string_view::npos) {
            raw = raw.substr(0, lt);
        }
        if (const auto last_dot = raw.rfind('.'); last_dot != std::string_view::npos) {
            raw = raw.substr(last_dot + 1);
        }
        return std::string(raw);
    };
    for (size_t i = 0; i < count; ++i) {
        if (pure_std[i]) {
            const auto& mod_name = program.units[result.instance_units[i]]->module.name;
            const Function* tmpl =
                i < instantiator.templates_.size() ? instantiator.templates_[i] : nullptr;
            const size_t owner_arity = tmpl ? tmpl->owner_generics : 0;
            std::string group_key;
            if (owner_arity > 0 && i < instantiator.args_of_.size() &&
                instantiator.args_of_[i].size() >= owner_arity) {
                std::vector<Type> owner_args(instantiator.args_of_[i].begin(),
                                             instantiator.args_of_[i].begin() +
                                                 static_cast<std::ptrdiff_t>(owner_arity));
                const std::string owner_name = owner_type_key(tmpl);
                std::string stem = mod_name;
                if (!owner_name.empty()) {
                    stem.push_back('.');
                    stem += owner_name;
                }
                group_key = instance_link_name(stem, owner_args);
            } else {
                group_key = mod_name + "$free";
            }
            std_groups[std::move(group_key)].push_back(i);
        } else {
            user_indices.push_back(i);
        }
    }
    const size_t std_buckets = std_groups.size();
    size_t std_ordinal = 0;
    for (auto& [_, members] : std_groups) {
        emit_instance_shard(instantiator, result, members, std_ordinal++, std_buckets, true);
    }
    if (user_indices.empty()) {
        return;
    }
    const size_t per_bucket =
        result.cross_unit_inline ? o2_user_instances_per_bucket : instances_per_bucket;
    size_t buckets = 1;
    while (buckets * per_bucket < user_indices.size()) {
        buckets *= 2;
    }
    std::vector<std::vector<size_t>> split(buckets);
    for (const size_t i : user_indices) {
        split[static_cast<size_t>(fnv_pair(result.instances[i]->link_name).first % buckets)]
            .push_back(i);
    }
    for (size_t bucket = 0; bucket < buckets; ++bucket) {
        auto& members = split[bucket];
        if (members.empty()) {
            continue;
        }
        emit_instance_shard(instantiator, result, members, bucket, buckets, false);
    }
}
void place_instances_in(Program& program, Partition& result);

void mark_generic_unit_exports(const Program& program, Partition& result) {
    for (size_t u = 0; u < program.units.size(); ++u) {
        for (const auto& f : program.units[u]->module.functions) {
            if (!f.generics.empty()) {
                // D116: an instance in another CGU may call this unit's private functions.
                for (const auto& g : program.units[u]->module.functions) {
                    if (g.generics.empty()) {
                        result.exported.insert(&g);
                        if (g.async_poll) {
                            result.exported.insert(g.async_poll);
                        }
                    }
                }
                for (const auto& gp : program.units[u]->module.synthesized_methods) {
                    if (gp->generics.empty()) {
                        result.exported.insert(gp.get());
                        if (gp->async_poll) {
                            result.exported.insert(gp->async_poll);
                        }
                    }
                }
                break;
            }
        }
    }
}

namespace fs = std::filesystem;

void evaluate_instance_verdicts(const Program& program, const Instantiator& inst,
                                const Partition& result, std::vector<uint8_t>& need_recheck,
                                std::optional<Digest>& out_slot,
                                std::optional<InstanceVerdictCache>& out_cache,
                                InstanceVerdictStats& stats,
                                std::vector<std::string>& out_status_labels) {
    const size_t n = result.instances.size();
    need_recheck.assign(n, 1);
    stats = {};
    stats.total_instances = n;
    out_status_labels.assign(n, "new");

    if (n == 0 || program.units.empty() || !instance_verdict_cache_enabled() ||
        RecheckMode() == "fault" || (program.body_summaries && !program.body_summaries->read)) {
        stats.new_count = n;
        return;
    }

    const Digest secret = program.body_summaries ? program.body_summaries->secret : cache_secret();
    const bool whole_program = result.cgus.size() == 1 && result.cgus[0].whole_program;
    const Digest slot_key = compute_instance_verdict_slot_key(
        secret, program, whole_program, result.cross_unit_inline, !RecheckMode().empty());
    out_slot = slot_key;

    const auto dir = instance_verdict_cache_directory();
    std::optional<InstanceVerdictCache> prev_cache;
    if (dir) {
        const fs::path file = *dir / (to_hex(slot_key) + ".iver");
        std::error_code ec;
        const bool existed = fs::exists(file, ec) && !ec;
        prev_cache =
            read_instance_verdict_cache(secret, file, instance_verdict_size_bound(n + 1024));
        if (prev_cache && DigestEqual(prev_cache->slot_key, slot_key)) {
            stats.cache_loaded = true;
        } else {
            if (existed) {
                stats.tamper_fallback = true;
                if (EnvironmentValue("AGNI_INTERNAL_TRACE_INSTANCE_VERDICTS") == "1") {
                    std::cerr << "[instance-verdict] invalid_or_tampered " << file.string() << "\n";
                }
            }
            prev_cache.reset();
        }
    }

    std::unordered_map<std::string_view, const InstanceVerdictEntry*> prev_by_id;
    if (prev_cache) {
        prev_by_id.reserve(prev_cache->entries.size());
        for (const auto& entry : prev_cache->entries) {
            prev_by_id.emplace(entry.instance_id, &entry);
        }
    }

    auto key_inputs = BuildVerdictInputs(program, inst, result, slot_key);
    const auto final_keys = ComputeVerdictKeys(secret, key_inputs, inst.callees_);

    InstanceVerdictCache next_cache;
    next_cache.slot_key = slot_key;
    next_cache.entries.reserve(n);

    for (size_t i = 0; i < n; ++i) {
        const auto& ki = key_inputs[i];
        InstanceVerdictEntry entry;
        entry.instance_id = ki.instance_id;
        entry.verdict_key = final_keys[i];
        entry.template_digest = ki.template_digest;
        entry.substitution_digest = ki.substitution_digest;
        entry.layout_digest = ki.layout_digest;
        entry.impl_digest = ki.impl_digest;
        entry.const_digest = ki.const_digest;
        entry.receiver_result_digest = ki.receiver_result_digest;
        entry.passed = true;
        entry.is_async =
            result.instances[i]->async_function || result.instances[i]->async_body != nullptr;
        entry.dep_keys = ki.dep_keys;

        if (const auto pit = prev_by_id.find(entry.instance_id); pit == prev_by_id.end()) {
            ++stats.new_count;
            need_recheck[i] = 1;
            out_status_labels[i] = "new";
        } else {
            const auto& prev = *pit->second;
            if (prev.passed && DigestEqual(prev.verdict_key, entry.verdict_key)) {
                ++stats.reused_count;
                need_recheck[i] = 0;
                out_status_labels[i] = "reused";
            } else {
                ++stats.invalidated_count;
                need_recheck[i] = 1;
                std::string_view reason = "dependency";
                if (!DigestEqual(prev.template_digest, entry.template_digest)) {
                    ++stats.inv_template;
                    reason = "template";
                } else if (!DigestEqual(prev.substitution_digest, entry.substitution_digest)) {
                    ++stats.inv_substitution;
                    reason = "substitution";
                } else if (!DigestEqual(prev.layout_digest, entry.layout_digest)) {
                    ++stats.inv_layout;
                    reason = "layout";
                } else if (!DigestEqual(prev.impl_digest, entry.impl_digest)) {
                    ++stats.inv_impl;
                    reason = "impl";
                } else if (!DigestEqual(prev.const_digest, entry.const_digest)) {
                    ++stats.inv_const;
                    reason = "const";
                } else if (!DigestEqual(prev.receiver_result_digest,
                                        entry.receiver_result_digest)) {
                    ++stats.inv_receiver_result;
                    reason = "receiver_result";
                } else {
                    ++stats.inv_dependency;
                    reason = "dependency";
                }
                out_status_labels[i] = "invalidated:" + std::string(reason);
            }
        }
        next_cache.entries.push_back(std::move(entry));
    }

    // Preserve prior cached entries whose instances were pruned or absent in a narrower build?
    // Keep current build's entries cleanly bounded.
    out_cache = std::move(next_cache);
}

void write_verdict_json_report(const fs::path& path, const InstanceVerdictStats& stats,
                               const InstanceVerdictCache* cache,
                               const std::vector<std::string>& labels) {
    auto json_esc = [](std::string_view s) {
        std::string out;
        out.reserve(s.size() + 8);
        for (const char raw_ch : s) {
            const unsigned char ch = static_cast<unsigned char>(raw_ch);
            if (ch == '"') {
                out += "\\\"";
            } else if (ch == '\\') {
                out += "\\\\";
            } else if (ch == '\n') {
                out += "\\n";
            } else if (ch < 0x20) {
                char buf[8];
                std::snprintf(buf, sizeof(buf), "\\u%04x", ch);
                out += buf;
            } else {
                out.push_back(static_cast<char>(ch));
            }
        }
        return out;
    };
    std::string body = "{\n";
    body += "  \"total_instances\": " + std::to_string(stats.total_instances) + ",\n";
    body += "  \"new\": " + std::to_string(stats.new_count) + ",\n";
    body += "  \"reused\": " + std::to_string(stats.reused_count) + ",\n";
    body += "  \"invalidated\": " + std::to_string(stats.invalidated_count) + ",\n";
    body += "  \"cache_loaded\": " + std::string(stats.cache_loaded ? "true" : "false") + ",\n";
    body +=
        "  \"tamper_fallback\": " + std::string(stats.tamper_fallback ? "true" : "false") + ",\n";
    body += "  \"written\": " + std::string(stats.written ? "true" : "false") + ",\n";
    body += "  \"invalidated_by_reason\": {";
    body += "\"template\": " + std::to_string(stats.inv_template) + ", ";
    body += "\"substitution\": " + std::to_string(stats.inv_substitution) + ", ";
    body += "\"layout\": " + std::to_string(stats.inv_layout) + ", ";
    body += "\"impl\": " + std::to_string(stats.inv_impl) + ", ";
    body += "\"const\": " + std::to_string(stats.inv_const) + ", ";
    body += "\"receiver_result\": " + std::to_string(stats.inv_receiver_result) + ", ";
    body += "\"dependency\": " + std::to_string(stats.inv_dependency) + "},\n";
    body += "  \"instances\": {\n";
    if (cache) {
        for (size_t i = 0; i < cache->entries.size() && i < labels.size(); ++i) {
            body += "    \"" + json_esc(cache->entries[i].instance_id) + "\": \"" +
                    json_esc(labels[i]) + "\"";
            if (i + 1 < cache->entries.size() && i + 1 < labels.size()) {
                body.push_back(',');
            }
            body.push_back('\n');
        }
    }
    body += "  }\n}\n";
    std::error_code ec;
    if (!path.parent_path().empty()) {
        fs::create_directories(path.parent_path(), ec);
    }
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (out) {
        out.write(body.data(), static_cast<std::streamsize>(body.size()));
    }
}

void run_verdict_and_recheck(Program& program, const Instantiator& inst,
                             Partition& result, uint64_t* borrow_work = nullptr) {
    std::vector<uint8_t> need_recheck;
    std::optional<Digest> slot_key;
    std::optional<InstanceVerdictCache> next_cache;
    InstanceVerdictStats stats;
    std::vector<std::string> labels;
    evaluate_instance_verdicts(program, inst, result, need_recheck, slot_key, next_cache, stats,
                               labels);
    RecheckInstances(program, result, need_recheck, borrow_work);

    const bool has_errors =
        std::any_of(program.units.begin(), program.units.end(), [](const auto& u) {
            return u && u->source && !u->source->diagnostics.empty();
        });
    if (!has_errors && next_cache && slot_key) {
        if (const auto dir = instance_verdict_cache_directory()) {
            if (const Digest secret =
                    program.body_summaries ? program.body_summaries->secret : cache_secret();
                write_instance_verdict_cache(secret, *dir, *next_cache)) {
                stats.written = true;
            }
        }
    }
    if (EnvironmentValue("AGNI_INTERNAL_TRACE_INSTANCE_VERDICTS") == "1") {
        std::cerr << "[instance-verdict] total=" << stats.total_instances
                  << " new=" << stats.new_count << " reused=" << stats.reused_count
                  << " invalidated=" << stats.invalidated_count
                  << " reasons(tpl=" << stats.inv_template << ",sub=" << stats.inv_substitution
                  << ",lay=" << stats.inv_layout << ",impl=" << stats.inv_impl
                  << ",const=" << stats.inv_const << ",recv=" << stats.inv_receiver_result
                  << ",dep=" << stats.inv_dependency << ")"
                  << " tamper=" << (stats.tamper_fallback ? 1 : 0)
                  << " written=" << (stats.written ? 1 : 0) << "\n";
    }
    if (const auto report = EnvironmentValue("AGNI_INTERNAL_INSTANCE_VERDICT_REPORT");
        report && !report->empty()) {
        write_verdict_json_report(fs::path(*report), stats, next_cache ? &*next_cache : nullptr,
                                  labels);
    }
    result.instance_verdict_hits = stats.reused_count;
    result.instance_verdict_misses = stats.new_count + stats.invalidated_count;
}
} // namespace

// HX1.4 (L1438): an instance error lands in the source of the unit that declares the generic
// (a std unit, another module); only the entry source is reported, so the diagnostics move
// there as the borrow check does (D202), or the build exits 1 with no diagnostic. Merged on
// success too, like check_borrows, so a diagnostic recorded without a Stop is not dropped.
void place_instances(Program& program, Partition& result) {
    if (program.units.empty()) {
        place_instances_in(program, result);
        return;
    }
    with_merged_diagnostics(*program.units[0]->source, program.units,
                            [&] { place_instances_in(program, result); });
}

namespace {
void place_instances_in(Program& program, Partition& result) {
    AstArenaScope arena_scope(ensure_arena(result).get());
    bool any = false;
    for (size_t u = 0; u < program.units.size(); ++u) {
        for (const auto& f : program.units[u]->module.functions) {
            if (!f.generics.empty() || (f.body && ContainsConstFor(*f.body))) {
                any = true;
                break;
            }
        }
        for (const auto& fp : program.units[u]->module.synthesized_methods) {
            if (!fp->generics.empty() || (fp->body && ContainsConstFor(*fp->body))) {
                any = true;
                break;
            }
        }
        if (any) {
            break;
        }
    }
    mark_generic_unit_exports(program, result);
    if (!any) {
        return; // no generic fn or const for: nothing to walk (gen_project stays as before)
    }
    Instantiator instantiator(program, result, CurrentInstanceCounters());
    // UA.2: expand any non-generic functions holding `const for` before rooting instances.
    std::unordered_map<const Function*, const Function*> expanded_non_generic;
    for (auto& cgu : result.cgus) {
        for (auto& entry : cgu.fns) {
            const Function* orig = entry.function;
            if (!orig->generics.empty() || !orig->body || !ContainsConstFor(*orig->body)) {
                continue;
            }
            const Function*& exp = expanded_non_generic[orig];
            if (!exp) {
                exp = instantiator.ExpandConcrete(*orig, entry.unit);
                if (result.exported.contains(orig)) {
                    result.exported.insert(exp);
                }
                result.functions[exp->link_name] = exp;
            }
            entry.function = exp;
        }
    }
    // c5 slice 5: drop glue of a concrete instance of a generic struct with a destructor calls
    // that destructor's instance; every CGU gets it (program.structures is name-ordered, so
    // the order is deterministic; narrowing to CGUs whose drop glue reaches it = debt).
    // Instantiating a generic fn (or a destructor) makes struct instances on demand
    // (substitute_instance_type: `Holder<T>` in `wrap<u8>`, an instance's fields, enum payloads),
    // so instantiate every CGU's calls and every destructor to a fixpoint first: each round
    // roots the destructors of the struct instances the previous round made.
    std::map<std::string, std::shared_ptr<InstanceCall>> destructors; // by struct name
    std::vector<size_t> owns;
    owns.reserve(result.cgus.size());
    for (const auto& cgu : result.cgus) {
        owns.push_back(cgu.fns.size());
    }
    const auto own_roots = [&](size_t c, std::vector<size_t>& roots) {
        const auto& cgu = result.cgus[c];
        for (size_t i = 0; i < owns[c]; ++i) {
            const auto [unit, function] = cgu.fns[i];
            auto visit = [&](const Expr& e) {
                if (e.instance_call) {
                    roots.push_back(instantiator.Instantiate(e.instance_call, e.span, unit));
                }
                if (e.dyn_slot_calls) { // d1b: a generic instance's vtable slots
                    for (const auto& call : *e.dyn_slot_calls) {
                        if (call) {
                            roots.push_back(instantiator.Instantiate(call, e.span, unit));
                        }
                    }
                }
            };
            if (function->body) {
                WalkStmt(*function->body, visit);
            }
        }
    };
    for (bool grew = true; grew;) {
        std::vector<std::pair<std::string, std::shared_ptr<InstanceCall>>> fresh;
        for (const auto& [name, s] : *program.structures) {
            if (!s->instance_of || !s->instance_of->destructor || s->poisoned) {
                continue;
            }
            if (std::any_of(s->instance_args.begin(), s->instance_args.end(),
                            [](const Type& t) { return TypeMentionsAnyParameter(t); })) {
                continue;
            }
            if (destructors.contains(name)) {
                continue;
            }
            auto call = std::make_shared<InstanceCall>();
            call->generic = s->instance_of->destructor;
            call->args = s->instance_args;
            fresh.emplace_back(name, std::move(call));
        }
        // c5 slice 7 (D486): generic enum destructors root the same way.
        for (const auto& [name, en] : *program.enumerations) {
            if (!en->instance_of || !en->instance_of->destructor || en->poisoned ||
                destructors.contains(name) ||
                std::any_of(en->instance_args.begin(), en->instance_args.end(),
                            [](const Type& t) { return TypeMentionsAnyParameter(t); })) {
                continue;
            }
            auto call = std::make_shared<InstanceCall>();
            call->generic = en->instance_of->destructor;
            call->args = en->instance_args;
            fresh.emplace_back(name, std::move(call));
        }
        // Collected first: instantiating below inserts into program.structures / enumerations.
        std::ranges::sort(fresh, [](const auto& a, const auto& b) { return a.first < b.first; });
        const size_t before = program.structures->size() + program.enumerations->size();
        for (auto& [name, call] : fresh) {
            instantiator.Instantiate(call, call->generic->span,
                                     instantiator.UnitDeclaring(call->generic));
            destructors.emplace(std::move(name), std::move(call));
        }
        std::vector<size_t> scratch;
        for (size_t c = 0; c < result.cgus.size(); ++c) {
            own_roots(c, scratch); // memoized: later rounds only look the instances up
        }
        grew =
            !fresh.empty() || program.structures->size() + program.enumerations->size() != before;
    }
    for (size_t c = 0; c < result.cgus.size(); ++c) {
        auto& cgu = result.cgus[c];
        std::vector<size_t> roots;
        roots.reserve(destructors.size());
        for (const auto& [name, call] : destructors) {
            roots.push_back(instantiator.Instantiate(call, call->generic->span,
                                                     instantiator.UnitDeclaring(call->generic)));
        }
        own_roots(c, roots);
        // The closure over nested instance calls, in first-use order.
        std::vector<bool> placed(result.instances.size(), false);
        std::vector<size_t> order;
        std::set<size_t> providers;
        // PF1.a (P-008): the nominal types the instances' arguments name, so the CGU's key folds
        // their transitive layout (a private struct in `ArrayList<S>` changes the clone's code).
        std::set<std::string> layout_types;
        for (size_t at = 0; at < roots.size(); ++at) {
            const size_t index = roots[at];
            if (placed[index]) {
                continue;
            }
            placed[index] = true;
            order.push_back(index);
            providers.insert(instantiator.owners_[index]);
            if ((cgu.whole_program || instantiator.owners_[index] != cgu.unit) &&
                index < instantiator.templates_.size() && instantiator.templates_[index]) {
                cgu.generic_providers.emplace_back(instantiator.owners_[index],
                                                   instantiator.templates_[index]);
            }
            for (const auto& argument : instantiator.args_of_[index]) {
                named_types(argument, layout_types);
            }
            providers.insert(instantiator.callee_units_[index].begin(),
                             instantiator.callee_units_[index].end());
            for (size_t callee : instantiator.callees_[index]) {
                roots.push_back(callee);
            }
        }
        sort_unique_generic_providers(cgu.generic_providers);
        // P2 b7 (D-P2.49): owned instances live in the instance shards; this CGU only
        // declares the ones it calls. Its key keeps the providers and layouts below (coarse:
        // the declarations need only the generics' signatures, D-P2.51).
        if (!result.instances_owned) {
            for (size_t index : order) {
                cgu.fns.push_back({result.instance_units[index], result.instances[index].get()});
            }
            result.instances_placed += order.size();
        }
        for (size_t unit : providers) {
            if (cgu.whole_program || unit != cgu.unit) {
                cgu.providers.push_back(unit);
            }
        }
        cgu.layout_types.assign(layout_types.begin(), layout_types.end());
    }
    // P2 a4: each instance's own layout roots, for a CGU that imports it (copy_key).
    result.instance_layout_types.resize(result.instances.size());
    for (size_t i = 0; i < result.instances.size() && i < instantiator.args_of_.size(); ++i) {
        std::set<std::string> names;
        for (const auto& argument : instantiator.args_of_[i]) {
            named_types(argument, names);
        }
        result.instance_layout_types[i].assign(names.begin(), names.end());
    }
    instantiator.FinishFrameLayouts();
    if (result.instances_owned) {
        own_instances(program, instantiator, result);
    }
    for (const auto& f : result.instances) {
        result.functions.emplace(f->link_name, f.get());
    }
    run_verdict_and_recheck(program, instantiator, result);
}
} // namespace

struct ReachableInstances {
    std::unique_ptr<Instantiator> instantiator;
};

ReachablePlan::ReachablePlan() = default;
ReachablePlan::~ReachablePlan() = default;
// NOLINTNEXTLINE(bugprone-exception-escape): Reachability move allocates on MSVC
ReachablePlan::ReachablePlan(ReachablePlan&&) noexcept = default;
ReachablePlan& ReachablePlan::operator=(ReachablePlan&&) noexcept = default;

ReachablePlan plan_reachable_instances(Program& program, Partition& result,
                                       const ReachabilityOptions& opts,
                                       const ReachabilityReplay& replay) {
    AstArenaScope arena_scope(ensure_arena(result).get());
    ReachablePlan plan;
    mark_generic_unit_exports(program, result);
    auto run = [&] {
        plan.state = std::make_unique<ReachableInstances>();
        plan.state->instantiator =
            std::make_unique<Instantiator>(program, result, CurrentInstanceCounters());
        ReachabilityExpander expander{
            [&](const Function& f, size_t unit) -> const Function* {
                return plan.state->instantiator->ExpandConcrete(f, unit);
            },
            [&](const std::shared_ptr<const InstanceCall>& call, Span span, size_t span_unit) {
                (void)plan.state->instantiator->Instantiate(call, span, span_unit);
            },
        };
        plan.reach = ComputeReachability(program, result, opts, expander, replay);
    };
    if (program.units.empty()) {
        run();
    } else {
        with_merged_diagnostics(*program.units[0]->source, program.units, run);
    }
    return plan;
}

namespace {
void collect_generic_destructors_for_fn(
    const Program& program, const Function& f, size_t fn_unit, const Reachability& reach,
    const ReachabilityReplay& replay, Instantiator& instantiator,
    std::unordered_set<std::string, StringHash, std::equal_to<>>& seen_nominals,
    std::vector<size_t>& roots) {
    if (reach.reachable_generic_destructors.empty()) {
        return;
    }
    std::vector<std::string> pending_nominals;
    auto push_nominal = [&](std::string_view name) {
        if (!name.empty() && name != "void" && !seen_nominals.contains(name)) {
            pending_nominals.emplace_back(name);
            seen_nominals.emplace(name);
        }
    };
    auto push_type = [&](const Type& root_type) {
        CollectConcreteNominals(root_type, push_nominal);
    };
    push_type(f.result);
    for (const auto& p : f.parameters) {
        push_type(p.type);
    }
    if (f.async_op) {
        push_type(f.async_op->type);
    }
    if (f.summary_skipped) {
        if (const auto* outgoing = replay.Outgoing(fn_unit, f)) {
            for (const auto& nom : outgoing->nominal_types) {
                push_nominal(nom);
            }
        }
    } else if (f.body) {
        WalkReachStmt(*f.body, [](const Expr&) {}, push_type);
    }
    while (!pending_nominals.empty()) {
        const std::string name = std::move(pending_nominals.back());
        pending_nominals.pop_back();
        if (program.structures) {
            if (const auto s_it = program.structures->find(name);
                s_it != program.structures->end()) {
                const Structure* s = s_it->second;
                if (s->instance_of && s->instance_of->destructor && !s->poisoned &&
                    reach.reachable_generic_destructors.contains(name)) {
                    auto call = std::make_shared<InstanceCall>();
                    call->generic = s->instance_of->destructor;
                    call->args = s->instance_args;
                    roots.push_back(instantiator.Instantiate(
                        call, call->generic->span, instantiator.UnitDeclaring(call->generic)));
                }
                for (const auto& field : s->fields) {
                    push_type(field.type);
                }
                for (const auto& arg : s->instance_args) {
                    push_type(arg);
                }
                continue;
            }
        }
        if (program.enumerations) {
            if (const auto e_it = program.enumerations->find(name);
                e_it != program.enumerations->end()) {
                const Enumeration* en = e_it->second;
                if (en->instance_of && en->instance_of->destructor && !en->poisoned &&
                    reach.reachable_generic_destructors.contains(name)) {
                    auto call = std::make_shared<InstanceCall>();
                    call->generic = en->instance_of->destructor;
                    call->args = en->instance_args;
                    roots.push_back(instantiator.Instantiate(
                        call, call->generic->span, instantiator.UnitDeclaring(call->generic)));
                }
                if (en->repr_type) {
                    push_type(*en->repr_type);
                }
                for (const auto& variant : en->variants) {
                    for (const auto& field : variant.fields) {
                        push_type(field.type);
                    }
                }
                for (const auto& arg : en->instance_args) {
                    push_type(arg);
                }
            }
        }
    }
}
} // namespace

void finalize_reachable_instances(Program& program, Partition& result, ReachablePlan& plan,
                                  const ReachabilityReplay& replay, uint64_t* borrow_work) {
    if (!plan.state || !plan.state->instantiator) {
        return;
    }
    AstArenaScope arena_scope(ensure_arena(result).get());
    auto finalize = [&] {
        auto& instantiator = *plan.state->instantiator;
        const size_t n_inst = result.instances.size();
        if (n_inst == 0) {
            RecheckInstances(program, result, {}, borrow_work);
            return;
        }
        std::vector<size_t> owns;
        owns.reserve(result.cgus.size());
        for (const auto& cgu : result.cgus) {
            owns.push_back(cgu.fns.size());
        }
        for (size_t c = 0; c < result.cgus.size(); ++c) {
            auto& cgu = result.cgus[c];
            std::vector<size_t> roots;
            std::unordered_set<std::string, StringHash, std::equal_to<>> seen_nominals;
            std::unordered_set<size_t> replayed_units;
            for (size_t i = 0; i < owns[c]; ++i) {
                const auto [unit, function] = cgu.fns[i];
                collect_generic_destructors_for_fn(program, *function, unit, plan.reach,
                                                   replay, instantiator, seen_nominals,
                                                   roots);
                if (function->summary_skipped) {
                    auto place_calls = [&](std::span<const ReachabilityReplay::Call> calls) {
                        for (const auto& call : calls) {
                            if (call && call->generic && !call->generic->builtin) {
                                roots.push_back(
                                    instantiator.Instantiate(call, call->generic->span, unit));
                            }
                        }
                    };
                    place_calls(replay.FunctionCalls(*function));
                    if (unit < replay.by_unit.size() && replayed_units.insert(unit).second) {
                        place_calls(replay.by_unit[unit]);
                    }
                } else if (function->body) {
                    auto visit = [&](const Expr& e) {
                        if (e.instance_call && !e.instance_call->generic->builtin) {
                            roots.push_back(
                                instantiator.Instantiate(e.instance_call, e.span, unit));
                        }
                        if (e.dyn_slot_calls) {
                            for (const auto& call : *e.dyn_slot_calls) {
                                if (call) {
                                    roots.push_back(instantiator.Instantiate(call, e.span, unit));
                                }
                            }
                        }
                    };
                    WalkStmt(*function->body, visit);
                }
            }
            std::vector<bool> placed(result.instances.size(), false);
            std::vector<size_t> order;
            std::set<size_t> providers;
            std::set<std::string> layout_types;
            for (size_t at = 0; at < roots.size(); ++at) {
                const size_t index = roots[at];
                if (index >= placed.size()) {
                    placed.resize(result.instances.size(), false);
                }
                if (placed[index]) {
                    continue;
                }
                placed[index] = true;
                order.push_back(index);
                providers.insert(instantiator.owners_[index]);
                if ((cgu.whole_program || instantiator.owners_[index] != cgu.unit) &&
                    index < instantiator.templates_.size() && instantiator.templates_[index]) {
                    cgu.generic_providers.emplace_back(instantiator.owners_[index],
                                                       instantiator.templates_[index]);
                }
                for (const auto& argument : instantiator.args_of_[index]) {
                    named_types(argument, layout_types);
                }
                providers.insert(instantiator.callee_units_[index].begin(),
                                 instantiator.callee_units_[index].end());
                for (size_t callee : instantiator.callees_[index]) {
                    roots.push_back(callee);
                }
                collect_generic_destructors_for_fn(
                    program, *result.instances[index], result.instance_units[index], plan.reach,
                    replay, instantiator, seen_nominals, roots);
            }
            sort_unique_generic_providers(cgu.generic_providers);
            if (!result.instances_owned) {
                for (size_t index : order) {
                    cgu.fns.push_back(
                        {result.instance_units[index], result.instances[index].get()});
                }
                result.instances_placed += order.size();
            }
            for (size_t unit : providers) {
                if (cgu.whole_program || unit != cgu.unit) {
                    cgu.providers.push_back(unit);
                }
            }
            cgu.layout_types.assign(layout_types.begin(), layout_types.end());
        }
        result.instance_layout_types.resize(result.instances.size());
        for (size_t i = 0; i < result.instances.size() && i < instantiator.args_of_.size(); ++i) {
            std::set<std::string> names;
            for (const auto& argument : instantiator.args_of_[i]) {
                named_types(argument, names);
            }
            result.instance_layout_types[i].assign(names.begin(), names.end());
        }
        instantiator.FinishFrameLayouts();
        if (result.instances_owned) {
            own_instances(program, instantiator, result);
        }
        for (const auto& f : result.instances) {
            result.functions.emplace(f->link_name, f.get());
        }
        run_verdict_and_recheck(program, instantiator, result, borrow_work);
    };
    if (program.units.empty()) {
        finalize();
    } else {
        with_merged_diagnostics(*program.units[0]->source, program.units, finalize);
    }
}

bool instance_recheck_forced() {
    return !RecheckMode().empty();
}

bool capture_partition_memo(const Program& program, const Partition& result,
                            const ReachablePlan* plan, PartitionMemo& memo) {
    memo.instances_owned = result.instances_owned;
    memo.cross_unit_inline = result.cross_unit_inline;
    memo.reachability_pruned = result.reachability_pruned;
    memo.instances_placed = result.instances_placed;

    memo.exported_fns.clear();
    memo.exported_fns.reserve(result.exported.size());
    for (const Function* fn : result.exported) {
        if (fn && !fn->link_name.empty()) {
            memo.exported_fns.emplace_back(fn->link_name);
        }
    }
    std::sort(memo.exported_fns.begin(), memo.exported_fns.end());

    memo.reached_extern_functions.clear();
    memo.reached_extern_functions.reserve(result.reached_extern_functions.size());
    for (const auto& [u, fn] : result.reached_extern_functions) {
        if (!fn || fn->link_name.empty() || u >= program.units.size()) {
            return false;
        }
        memo.reached_extern_functions.push_back({static_cast<uint32_t>(u), fn->link_name});
    }

    memo.reached_extern_globals.clear();
    memo.reached_extern_globals.reserve(result.reached_extern_globals.size());
    for (const auto& [u, g] : result.reached_extern_globals) {
        if (!g || u >= program.units.size()) {
            return false;
        }
        const std::string name = g->link_name.empty() ? g->name : g->link_name;
        if (name.empty()) {
            return false;
        }
        memo.reached_extern_globals.push_back({static_cast<uint32_t>(u), name});
    }

    memo.const_for_fns.clear();
    if (plan) {
        std::unordered_map<const Function*, size_t> expanded_unit_of;
        for (size_t i = 0; i < result.expanded_functions.size(); ++i) {
            if (i < result.expanded_units.size()) {
                expanded_unit_of.emplace(result.expanded_functions[i].get(),
                                         result.expanded_units[i]);
            }
        }
        for (const auto& [orig, exp] : plan->reach.expanded_non_generic) {
            if (!orig || !exp || orig->link_name.empty()) {
                continue;
            }
            const auto uit = expanded_unit_of.find(exp);
            if (uit == expanded_unit_of.end()) {
                continue;
            }
            memo.const_for_fns.push_back({static_cast<uint32_t>(uit->second), orig->link_name});
        }
        std::sort(memo.const_for_fns.begin(), memo.const_for_fns.end(),
                  [](const MemoFnRef& a, const MemoFnRef& b) {
                      if (a.unit != b.unit) {
                          return a.unit < b.unit;
                      }
                      return a.link_name < b.link_name;
                  });
    }

    const Instantiator* inst = plan && plan->state ? plan->state->instantiator.get() : nullptr;
    if (!result.instances.empty() && !inst) {
        return false;
    }

    std::unordered_map<const Function*, uint32_t> inst_index_of;
    inst_index_of.reserve(result.instances.size());
    memo.instances.clear();
    memo.instances.reserve(result.instances.size());
    for (size_t i = 0; i < result.instances.size(); ++i) {
        const auto& fn = result.instances[i];
        if (!fn || !inst || i >= result.instance_units.size() || i >= inst->templates_.size() ||
            i >= inst->args_of_.size() || !inst->templates_[i]) {
            return false;
        }
        inst_index_of.emplace(fn.get(), static_cast<uint32_t>(i));
        MemoInstanceSpec spec;
        spec.unit = static_cast<uint32_t>(result.instance_units[i]);
        spec.is_async_poll = fn->async_body != nullptr;
        spec.template_link_name = inst->templates_[i]->link_name;
        spec.link_name = fn->link_name;
        spec.encoded_args.reserve(inst->args_of_[i].size());
        for (const auto& arg : inst->args_of_[i]) {
            auto enc = encode_memo_type(program, arg);
            if (enc.empty()) {
                return false;
            }
            spec.encoded_args.push_back(std::move(enc));
        }
        if (i < result.instance_layout_types.size()) {
            spec.layout_types = result.instance_layout_types[i];
        }
        memo.instances.push_back(std::move(spec));
    }

    memo.cgus.clear();
    memo.cgus.reserve(result.cgus.size());
    for (const auto& cgu : result.cgus) {
        MemoCguSpec mc;
        mc.unit = static_cast<uint32_t>(cgu.unit);
        mc.bucket = static_cast<uint32_t>(cgu.bucket);
        mc.buckets = static_cast<uint32_t>(cgu.buckets);
        mc.entry = cgu.entry;
        mc.whole_program = cgu.whole_program;
        mc.statics = cgu.statics;
        mc.instances = cgu.instances;
        mc.std_instances = cgu.std_instances;
        for (const auto& cf : cgu.fns) {
            if (!cf.function || cf.function->link_name.empty()) {
                return false;
            }
            if (cf.function->instance) {
                const auto it = inst_index_of.find(cf.function);
                if (it == inst_index_of.end()) {
                    return false;
                }
                mc.placed_instances.push_back(it->second);
            } else {
                mc.non_generic_fns.push_back(
                    {static_cast<uint32_t>(cf.unit), cf.function->link_name});
            }
        }
        mc.providers.reserve(cgu.providers.size());
        for (const size_t pv : cgu.providers) {
            mc.providers.push_back(static_cast<uint32_t>(pv));
        }
        mc.generic_providers.reserve(cgu.generic_providers.size());
        for (const auto& [gu, tmpl] : cgu.generic_providers) {
            if (!tmpl || tmpl->link_name.empty()) {
                return false;
            }
            mc.generic_providers.push_back({static_cast<uint32_t>(gu), tmpl->link_name});
        }
        mc.layout_types = cgu.layout_types;
        memo.cgus.push_back(std::move(mc));
    }
    return true;
}

bool materialize_partition_memo(Program& program, const PartitionMemo& memo,
                                Partition& result) {
    const size_t n_units = program.units.size();
    if (memo.unit_placements.size() != n_units || memo.instances_owned != result.instances_owned ||
        memo.cross_unit_inline != result.cross_unit_inline) {
        return false;
    }

    std::unordered_map<std::string_view, std::pair<size_t, const Function*>> tmpl_by_link;
    tmpl_by_link.reserve(memo.instances.size() + 16);
    std::vector<uint8_t> tmpl_unit_indexed(n_units, 0);
    auto get_tmpl = [&](size_t u, std::string_view link_name) -> const Function* {
        if (u >= n_units) {
            return nullptr;
        }
        if (!tmpl_unit_indexed[u]) {
            tmpl_unit_indexed[u] = 1;
            const auto& mod = program.units[u]->module;
            for (const auto& f : mod.functions) {
                if (!f.generics.empty()) {
                    tmpl_by_link.emplace(f.link_name, std::pair{u, &f});
                }
            }
            for (const auto& fp : mod.synthesized_methods) {
                if (!fp->generics.empty()) {
                    tmpl_by_link.emplace(fp->link_name, std::pair{u, fp.get()});
                    if (fp->async_poll) {
                        tmpl_by_link.emplace(fp->async_poll->link_name,
                                             std::pair{u, fp->async_poll});
                    }
                }
            }
        }
        const auto it = tmpl_by_link.find(link_name);
        return (it != tmpl_by_link.end() && it->second.first == u) ? it->second.second : nullptr;
    };

    for (const auto& name : memo.exported_fns) {
        const auto fit = result.functions.find(name);
        if (fit == result.functions.end()) {
            return false;
        }
        result.exported.insert(fit->second);
    }

    result.reached_extern_functions.reserve(memo.reached_extern_functions.size());
    for (const auto& ref : memo.reached_extern_functions) {
        if (ref.unit >= n_units) {
            return false;
        }
        const Function* found = nullptr;
        for (const auto& f : program.units[ref.unit]->module.functions) {
            if (f.c_abi == Function::CAbi::Extern && f.link_name == ref.link_name) {
                found = &f;
                break;
            }
        }
        if (!found) {
            return false;
        }
        result.reached_extern_functions.emplace_back(ref.unit, found);
    }

    result.reached_extern_globals.reserve(memo.reached_extern_globals.size());
    for (const auto& ref : memo.reached_extern_globals) {
        if (ref.unit >= n_units) {
            return false;
        }
        const GlobalDeclaration* found = nullptr;
        for (const auto& g : program.units[ref.unit]->module.globals) {
            if (g.c_extern && (g.link_name.empty() ? g.name : g.link_name) == ref.link_name) {
                found = &g;
                break;
            }
        }
        if (!found) {
            return false;
        }
        result.reached_extern_globals.emplace_back(ref.unit, found);
    }

    bool materialized = false;
    auto run_materialize = [&] {
        AstArenaScope arena_scope(ensure_arena(result).get());
        Instantiator instantiator(program, result, CurrentInstanceCounters(),
                                  Instantiator::Mode::kReplay);
        for (const auto& inst : memo.instances) {
            if (inst.is_async_poll) {
                instantiator.SetHasGenericFrames(true);
                break;
            }
        }

        for (const auto& ref : memo.const_for_fns) {
            if (ref.unit >= n_units) {
                return;
            }
            const auto fit = result.functions.find(ref.link_name);
            if (fit == result.functions.end() || !fit->second->body) {
                return;
            }
            const Function* orig = fit->second;
            const Function* exp = instantiator.ExpandConcrete(*orig, ref.unit);
            if (result.exported.contains(orig)) {
                result.exported.insert(exp);
            }
            result.functions[exp->link_name] = exp;
            if (result.cross_unit_inline) {
                result.function_units.emplace(exp, ref.unit);
            }
        }

        const bool trace_mat = EnvironmentValue("AGNI_INTERNAL_TRACE_PARTITION_MEMO") == "1";
        const size_t k = memo.instances.size();
        const auto mt0 =
            trace_mat ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        result.instances.reserve(k);
        result.instance_units.reserve(k);
        result.instance_layout_types.resize(k);
        struct BodyJob {
            size_t idx = 0;
            const Function* tmpl = nullptr;
            std::vector<Type> args;
            size_t unit = 0;
            std::string_view link_name;
            int next_sym = 0;
        };
        std::vector<BodyJob> parallel_jobs;
        std::vector<BodyJob> serial_jobs;
        parallel_jobs.reserve(k);
        struct TmplMeta {
            int next_sym = 0;
            bool safe = false;
            std::vector<Instantiator::ParamWarmSpec> param_types;
        };
        auto analyze_tmpl = [&](const Function& tmpl) -> TmplMeta {
            TmplMeta meta;
            meta.next_sym = MaxSymbolInFn(tmpl) + 1;
            if (!tmpl.body) {
                return meta;
            }
            std::unordered_set<std::string_view> seen_types;
            auto record_type = [&](const auto& self, const Type& t) -> void {
                if (((t.traits && t.traits->parametric) || t.form == Type::Result) &&
                    !t.name.empty() && seen_types.insert(t.name.str()).second) {
                    Instantiator::ParamWarmSpec spec{&t, nullptr, -1};
                    if (t.traits && t.traits->parametric) {
                        const void* owner_decl = nullptr;
                        const std::vector<Type>* inst_args = nullptr;
                        if (const Structure* st = instantiator.FindStructure(t.name);
                            st && st->instance_of) {
                            owner_decl = st->instance_of;
                            inst_args = &st->instance_args;
                        } else if (const Enumeration* en = instantiator.FindEnumeration(t.name);
                                   en && en->instance_of) {
                            owner_decl = en->instance_of;
                            inst_args = &en->instance_args;
                        }
                        if (owner_decl && inst_args && inst_args->size() == 1 &&
                            (*inst_args)[0].form == Type::Parameter) {
                            for (size_t gi = 0; gi < tmpl.generics.size(); ++gi) {
                                if (tmpl.generics[gi].name == (*inst_args)[0].name) {
                                    spec.owner_decl = owner_decl;
                                    spec.single_arg_idx = static_cast<int>(gi);
                                    break;
                                }
                            }
                        }
                    }
                    meta.param_types.push_back(spec);
                }
                if (t.element) {
                    self(self, *t.element);
                }
                if (t.error) {
                    self(self, *t.error);
                }
                if (t.params) {
                    for (const auto& p : *t.params) {
                        self(self, p);
                    }
                }
            };
            record_type(record_type, tmpl.result);
            for (const auto& p : tmpl.parameters) {
                record_type(record_type, p.type);
            }
            bool safe = true;
            std::function<void(const Expr&)> inspect_e;
            std::function<void(const Stmt&)> inspect_s;
            inspect_e = [&](const Expr& e) {
                if (e.kind == Expr::Boolean && e.link_name == deferred_static_assert_mark) {
                    safe = false;
                }
                record_type(record_type, e.type);
                record_type(record_type, e.cast_type);
                for (const auto& a : e.args) {
                    if (a) {
                        inspect_e(*a);
                    }
                }
                for (const auto& arm : e.arms) {
                    if (arm) {
                        if (arm->guard) {
                            inspect_e(*arm->guard);
                        }
                        if (arm->expr) {
                            inspect_e(*arm->expr);
                        }
                        if (arm->body) {
                            inspect_s(*arm->body);
                        }
                    }
                }
            };
            inspect_s = [&](const Stmt& st) {
                if (st.kind == Stmt::ConstFor) {
                    safe = false;
                }
                record_type(record_type, st.type);
                if (st.destructure) {
                    record_type(record_type, st.destructure->type);
                }
                if (st.init) {
                    inspect_s(*st.init);
                }
                if (st.condition) {
                    inspect_e(*st.condition);
                }
                if (st.place) {
                    inspect_e(*st.place);
                }
                if (st.expr) {
                    inspect_e(*st.expr);
                }
                if (st.increment) {
                    inspect_s(*st.increment);
                }
                for (const auto& ch : st.statements) {
                    if (ch) {
                        inspect_s(*ch);
                    }
                }
                if (st.body) {
                    inspect_s(*st.body);
                }
                if (st.otherwise) {
                    inspect_s(*st.otherwise);
                }
            };
            inspect_s(*tmpl.body);
            meta.safe = safe;
            return meta;
        };
        std::unordered_map<const Function*, TmplMeta> tmpl_meta;
        auto get_tmpl_meta = [&](const Function& tmpl) -> const TmplMeta& {
            if (const auto it = tmpl_meta.find(&tmpl); it != tmpl_meta.end()) {
                return it->second;
            }
            return tmpl_meta.emplace(&tmpl, analyze_tmpl(tmpl)).first->second;
        };
        std::unordered_map<const void*, std::unordered_set<std::string_view>> warmed_single;
        std::unordered_map<std::string_view, Type> decoded_arg_cache;

        size_t user_work = 0, std_work = 0;
        double decode_ms = 0.0, create_ms = 0.0;
        for (size_t i = 0; i < k; ++i) {
            const auto& spec = memo.instances[i];
            if (spec.unit >= n_units) {
                return;
            }
            result.instance_layout_types[i] = spec.layout_types;
            if (spec.is_async_poll) {
                if (result.instances.size() <= i || !result.instances[i] ||
                    result.instances[i]->link_name != spec.link_name) {
                    return;
                }
                continue;
            }
            const auto dt0 = trace_mat ? std::chrono::steady_clock::now()
                                       : std::chrono::steady_clock::time_point{};
            const Function* tmpl = get_tmpl(spec.unit, spec.template_link_name);
            if (!tmpl || tmpl->generics.size() != spec.encoded_args.size()) {
                return;
            }
            std::vector<Type> args;
            args.reserve(spec.encoded_args.size());
            for (const auto& enc : spec.encoded_args) {
                if (const auto cit = decoded_arg_cache.find(enc); cit != decoded_arg_cache.end()) {
                    args.push_back(cit->second);
                    continue;
                }
                auto decoded = decode_memo_type(program, enc);
                if (!decoded) {
                    return;
                }
                decoded_arg_cache.emplace(enc, *decoded);
                args.push_back(std::move(*decoded));
            }
            const auto dt1 = trace_mat ? std::chrono::steady_clock::now()
                                       : std::chrono::steady_clock::time_point{};
            if (tmpl->async_function) {
                const auto created =
                    instantiator.CreateMemoized(tmpl, std::move(args), spec.unit, spec.link_name);
                if (!created || *created != i) {
                    return;
                }
            } else {
                if (program.units[spec.unit]->shipped_std) {
                    ++std_work;
                } else {
                    ++user_work;
                }
                const auto& meta = get_tmpl_meta(*tmpl);
                if (meta.safe && !meta.param_types.empty()) {
                    instantiator.PrewarmMemoTypes(*tmpl, args, spec.unit, meta.param_types,
                                                  spec.encoded_args, warmed_single);
                }
                result.instances.push_back(nullptr);
                result.instance_units.push_back(spec.unit);
                auto& dst = meta.safe ? parallel_jobs : serial_jobs;
                dst.push_back({i, tmpl, std::move(args), spec.unit, spec.link_name, meta.next_sym});
            }
            const auto dt2 = trace_mat ? std::chrono::steady_clock::now()
                                       : std::chrono::steady_clock::time_point{};
            if (trace_mat) {
                decode_ms += std::chrono::duration<double, std::milli>(dt1 - dt0).count();
                create_ms += std::chrono::duration<double, std::milli>(dt2 - dt1).count();
            }
        }
        if (active_work) {
            if (user_work > 0) {
                auto& uc = active_work->for_unit(false);
                uc.instances_requested += user_work;
                uc.instances_created += user_work;
            }
            if (std_work > 0) {
                auto& sc = active_work->for_unit(true);
                sc.instances_requested += std_work;
                sc.instances_created += std_work;
            }
        }
        if (result.instances.size() != k) {
            return;
        }
        const auto mt1 =
            trace_mat ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        size_t par_workers = 0;
        if (!parallel_jobs.empty()) {
            const size_t max_w = std::max<size_t>(1, PhysicalCpus());
            const size_t by_size = std::max<size_t>(1, parallel_jobs.size() / 256);
            const size_t workers = parallel_jobs.size() < 256 ? 1 : std::min(max_w, by_size);
            par_workers = workers;
            if (workers == 1) {
                for (const auto& job : parallel_jobs) {
                    auto f =
                        instantiator.CreateMemoShell(*job.tmpl, job.args, job.unit, job.link_name);
                    instantiator.CloneMemoBody(*f, *job.tmpl, job.args, job.unit, job.next_sym);
                    result.instances[job.idx] = std::move(f);
                }
            } else {
                std::vector<std::shared_ptr<AstArena>> worker_arenas(workers);
                std::vector<std::unique_ptr<Instantiator>> worker_insts(workers);
                std::vector<uint8_t> needs_serial(parallel_jobs.size(), 0);
                std::vector<const char*> bail_why(parallel_jobs.size(), nullptr);
                const size_t total_jobs = parallel_jobs.size();
                const auto escaped = RunPool(workers, workers, [&](size_t w) {
                    const size_t lo = (total_jobs * w) / workers;
                    const size_t hi = (total_jobs * (w + 1)) / workers;
                    auto arena = std::make_shared<AstArena>();
                    AstArenaScope scope(arena.get());
                    auto w_inst = std::make_unique<Instantiator>(
                        program, result, CurrentInstanceCounters(),
                        Instantiator::Mode::kParallelReplay);
                    w_inst->SetHasGenericFrames(instantiator.GetHasGenericFrames());
                    for (size_t j = lo; j < hi; ++j) {
                        const auto& job = parallel_jobs[j];
                        try {
                            auto f = w_inst->CreateMemoShell(*job.tmpl, job.args, job.unit,
                                                             job.link_name);
                            w_inst->CloneMemoBody(*f, *job.tmpl, job.args, job.unit, job.next_sym);
                            result.instances[job.idx] = std::move(f);
                        } catch (const Instantiator::MemoNeedsSerial& ex) {
                            needs_serial[j] = 1;
                            bail_why[j] = ex.why;
                        }
                    }
                    worker_arenas[w] = std::move(arena);
                    worker_insts[w] = std::move(w_inst);
                    return true;
                });
                for (const auto& error : escaped) {
                    if (error) {
                        std::rethrow_exception(error);
                    }
                }
                for (size_t w = 0; w < workers; ++w) {
                    if (worker_arenas[w]) {
                        result.retained_arenas.push_back(std::move(worker_arenas[w]));
                    }
                    if (worker_insts[w]) {
                        instantiator.MergeStorage(*worker_insts[w]);
                    }
                }
                for (size_t j = 0; j < total_jobs; ++j) {
                    if (needs_serial[j]) {
                        serial_jobs.push_back(std::move(parallel_jobs[j]));
                    }
                }
                if (trace_mat) {
                    std::unordered_map<std::string_view, size_t> why_counts;
                    for (size_t j = 0; j < total_jobs; ++j) {
                        if (needs_serial[j] && bail_why[j]) {
                            ++why_counts[bail_why[j]];
                        }
                    }
                    for (const auto& [rw, rc] : why_counts) {
                        std::cerr << "  bail " << rw << "=" << rc << "\n";
                    }
                }
            }
        }
        const auto mt_par =
            trace_mat ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        for (const auto& job : serial_jobs) {
            auto f = instantiator.CreateMemoShell(*job.tmpl, job.args, job.unit, job.link_name);
            instantiator.CloneMemoBody(*f, *job.tmpl, job.args, job.unit, job.next_sym);
            result.instances[job.idx] = std::move(f);
        }
        const auto mt_ser =
            trace_mat ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        instantiator.FinishFrameLayouts();
        result.functions.reserve(result.functions.size() + result.instances.size());
        for (const auto& f : result.instances) {
            result.functions.emplace(f->link_name, f.get());
        }
        const auto mt2 =
            trace_mat ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        if (trace_mat) {
            create_ms += std::chrono::duration<double, std::milli>(mt2 - mt1).count();
        }

        if (result.cross_unit_inline) {
            result.unit_buckets.assign(n_units, 1);
            result.unit_origins.resize(n_units, CopyOrigin::root);
            for (size_t u = 0; u < n_units; ++u) {
                const auto& unit = *program.units[u];
                result.unit_origins[u] = unit.shipped_std                        ? CopyOrigin::std
                                         : same_package(unit, *program.units[0]) ? CopyOrigin::root
                                                                                 : CopyOrigin::dep;
            }
            for (size_t i = 0; i < result.instances.size(); ++i) {
                result.function_units.emplace(result.instances[i].get(), result.instance_units[i]);
                result.instance_indices.emplace(result.instances[i].get(), i);
            }
        }

        result.cgus.reserve(memo.cgus.size());
        for (const auto& mc : memo.cgus) {
            if (n_units > 0 && mc.unit >= n_units) {
                return;
            }
            Cgu cgu;
            cgu.unit = mc.unit;
            cgu.bucket = mc.bucket;
            cgu.buckets = mc.buckets;
            cgu.entry = mc.entry;
            cgu.whole_program = mc.whole_program;
            cgu.statics = mc.statics;
            cgu.instances = mc.instances;
            cgu.std_instances = mc.std_instances;
            if (result.cross_unit_inline && !cgu.instances &&
                cgu.unit < result.unit_buckets.size()) {
                result.unit_buckets[cgu.unit] = std::max<size_t>(1, mc.buckets);
            }
            cgu.fns.reserve(mc.non_generic_fns.size() + mc.placed_instances.size());
            for (const auto& fn_ref : mc.non_generic_fns) {
                if (fn_ref.unit >= n_units) {
                    return;
                }
                const auto fit = result.functions.find(fn_ref.link_name);
                if (fit == result.functions.end()) {
                    return;
                }
                cgu.fns.push_back({fn_ref.unit, fit->second});
            }
            for (const uint32_t idx : mc.placed_instances) {
                if (idx >= result.instances.size()) {
                    return;
                }
                cgu.fns.push_back({result.instance_units[idx], result.instances[idx].get()});
            }
            cgu.providers.reserve(mc.providers.size());
            for (const uint32_t p : mc.providers) {
                if (p >= n_units) {
                    return;
                }
                cgu.providers.push_back(p);
            }
            cgu.generic_providers.reserve(mc.generic_providers.size());
            for (const auto& gp : mc.generic_providers) {
                const Function* tmpl = get_tmpl(gp.unit, gp.link_name);
                if (!tmpl) {
                    return;
                }
                cgu.generic_providers.emplace_back(gp.unit, tmpl);
            }
            cgu.layout_types = mc.layout_types;
            result.cgus.push_back(std::move(cgu));
        }

        result.instances_placed = static_cast<size_t>(memo.instances_placed);
        result.reachability_pruned = memo.reachability_pruned;
        result.instance_verdict_hits = result.instances.size();
        result.instance_verdict_misses = 0;
        const auto mt3 =
            trace_mat ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        if (trace_mat) {
            auto ms = [](auto a, auto b) {
                return std::chrono::duration<double, std::milli>(b - a).count();
            };
            std::cerr << "[partition-memo-mat] init=" << ms(mt0, mt0) << " decode=" << decode_ms
                      << " create=" << create_ms << " par_ms=" << ms(mt1, mt_par)
                      << " ser_ms=" << ms(mt_par, mt_ser) << " fn_map=" << ms(mt_ser, mt2)
                      << " cgus=" << ms(mt2, mt3) << " par=" << parallel_jobs.size()
                      << " ser=" << serial_jobs.size() << " workers=" << par_workers << "\n";
        }
        materialized = true;
    };

    if (program.units.empty()) {
        run_materialize();
    } else {
        with_merged_diagnostics(*program.units[0]->source, program.units, run_materialize);
    }
    return materialized;
}
} // namespace crux
