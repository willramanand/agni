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
#include "borrow/check.h"
#include "cache/instance_verdict.h"
#include "cache/partition_memo.h"
#include "const_eval.hpp"
#include "diagnostic_render.hpp"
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
#include "model/storage_layout.h"
#include "model/store_plan.h"
#include "model/type.h"
#include "model/type_encoding.h"
#include "model/type_name.h"
#include "model/unit.h"
#include "model/wide_constant.h"
#include "partition/instance_queries.h"
#include "partition/instance_walk.h"
#include "partition/instantiator.h"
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
#include <mutex>
#include <optional>
#include <set>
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
void place_instances_in(const Program& program, Partition& result);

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

void run_recheck_mode(const Program& program, const Partition& result,
                      const std::vector<uint8_t>* need_recheck = nullptr,
                      uint64_t* borrow_work = nullptr) {
    if (RecheckDisabled()) {
        return;
    }
    const auto recheck_borrows =
        instance_borrow_checker(const_cast<Program&>(program), borrow_work);
    for (size_t i = 0; i < result.instances.size(); ++i) {
        if (need_recheck && i < need_recheck->size() && !(*need_recheck)[i]) {
            continue;
        }
        auto& f = *result.instances[i];
        if (f.async_body) {
            continue; // R9 s5: the transformed async poll body is not the checked shape
        }
        const size_t unit = result.instance_units[i];
        auto& source = *program.units[unit]->source;
        const auto residue = [&](const Type& t, Span span) {
            if (type_mentions_any_parameter(t)) {
                source.fail("E9000",
                            "internal compiler error: instance '" + f.link_name +
                                "' keeps a type parameter in " +
                                display_diagnostic_type(program, t) +
                                " after substitution; please report",
                            span);
            }
        };
        residue(f.result, f.span);
        for (const auto& p : f.parameters) {
            residue(p.type, f.span);
        }
        struct Visit {
            const decltype(residue)& residue;
            Source& source;
            void operator()(const Expr& e) const {
                residue(e.type, e.span);
                if (e.kind == Expr::Cast) {
                    residue(e.cast_type, e.span);
                }
            }
            void operator()(const Stmt& st) const {
                if (st.kind == Stmt::ConstFor && st.body) {
                    source.fail("E9000",
                                "internal compiler error: unexpanded `const for` survived "
                                "instantiation",
                                st.span);
                }
                residue(st.type, st.span);
                if (st.annotation) {
                    residue(*st.annotation, st.span);
                }
            }
        } visit{residue, source};
        if (f.body) {
            WalkStmt(*f.body, visit);
        }
        // R9 s5: `async_transform_instance` mutates an `async fn` instance's `f.body` in place
        // (e.g. rewriting `discard await op` into `let $awaitN = await op`), so only recheck
        // borrow rules on untransformed bodies.
        if (!f.async_op) {
            recheck_borrows(unit, f);
        }
    }
    for (size_t i = 0; i < result.expanded_functions.size(); ++i) {
        auto& f = *result.expanded_functions[i];
        const size_t unit = result.expanded_units[i];
        auto& source = *program.units[unit]->source;
        const auto residue = [&](const Type& t, Span span) {
            if (type_mentions_any_parameter(t)) {
                source.fail("E9000",
                            "internal compiler error: expanded fn '" + f.link_name +
                                "' keeps a type parameter in " +
                                display_diagnostic_type(program, t) +
                                " after substitution; please report",
                            span);
            }
        };
        struct Visit {
            const decltype(residue)& residue;
            Source& source;
            void operator()(const Expr& e) const {
                residue(e.type, e.span);
            }
            void operator()(const Stmt& st) const {
                if (st.kind == Stmt::ConstFor && st.body) {
                    source.fail("E9000",
                                "internal compiler error: unexpanded `const for` survived "
                                "concrete expansion",
                                st.span);
                }
                residue(st.type, st.span);
            }
        } visit{residue, source};
        if (f.body) {
            WalkStmt(*f.body, visit);
        }
        // R9 s5: `async_transform_instance` mutates an `async fn` instance's `f.body` in place
        // (e.g. rewriting `discard await op` into `let $awaitN = await op`), so only recheck
        // borrow rules on untransformed bodies.
        if (!f.async_op) {
            recheck_borrows(unit, f);
        }
    }
}

namespace fs = std::filesystem;

std::mutex g_verdict_stats_mu;
InstanceVerdictStats g_last_verdict_stats{};

void verdict_field(Hasher& h, std::string_view sv) {
    const uint64_t len = static_cast<uint64_t>(sv.size());
    h.update(&len, sizeof(len));
    if (!sv.empty()) {
        h.update(sv.data(), sv.size());
    }
}

void verdict_u64(Hasher& h, uint64_t v) {
    h.update(&v, sizeof(v));
}

void hash_wide(Hasher& h, Wide w) {
    std::array<uint64_t, 4> words{};
    static_assert(sizeof(Wide) == sizeof(words));
    std::memcpy(words.data(), &w, sizeof(words));
    h.update(words.data(), sizeof(words));
}

void hash_wide_const(Hasher& h, const WideConstant& wc) {
    verdict_u64(h, wc ? 1u : 0u);
    if (wc) {
        hash_wide(h, *wc);
    }
}

void hash_store_plan(Hasher& h, const StorePlan& plan) {
    verdict_u64(h, plan ? plan->size() : 0);
    if (plan) {
        for (const auto& si : *plan) {
            verdict_u64(h, si.dest);
            verdict_u64(h, (si.exact ? 1u : 0u) | (si.whole ? 2u : 0u) | (si.opaque ? 4u : 0u));
            verdict_u64(h, si.sources.size());
            for (const auto& src : si.sources) {
                verdict_u64(h, src.index);
                verdict_u64(h, static_cast<uint64_t>(src.kind));
            }
        }
    }
}

void hash_type_structural(Hasher& h, const Type& t, int depth = 0) {
    if (depth > 32) {
        verdict_field(h, "#depth");
        return;
    }
    verdict_u64(h, static_cast<uint64_t>(t.form));
    verdict_field(h, t.name.str());
    verdict_u64(h, t.length);
    verdict_field(h, t.length_text);
    verdict_u64(h, t.borrow_parameter() ? 1u : 0u);
    verdict_u64(h, t.copyable() ? 1u : 0u);
    if (t.traits) {
        uint64_t bits = 0;
        bits |= (t.traits->copyable ? 1ull : 0ull) << 0;
        bits |= (t.traits->cleanup ? 1ull : 0ull) << 1;
        bits |= (t.traits->destructor ? 1ull : 0ull) << 2;
        bits |= (t.traits->enumeration ? 1ull : 0ull) << 3;
        bits |= (t.traits->results ? 1ull : 0ull) << 4;
        bits |= (t.traits->parametric ? 1ull : 0ull) << 5;
        bits |= (t.traits->never_drops ? 1ull : 0ull) << 6;
        bits |= (t.traits->interior_root ? 1ull : 0ull) << 7;
        bits |= (t.traits->interior ? 1ull : 0ull) << 8;
        bits |= (t.traits->borrows ? 1ull : 0ull) << 9;
        bits |= (t.traits->mutable_borrows ? 1ull : 0ull) << 10;
        bits |= (t.traits->loan_drop ? 1ull : 0ull) << 11;
        bits |= (t.traits->linear_root ? 1ull : 0ull) << 12;
        bits |= (t.traits->linear ? 1ull : 0ull) << 13;
        bits |= (t.traits->released_linear ? 1ull : 0ull) << 14;
        bits |= (t.traits->share ? 1ull : 0ull) << 15;
        bits |= (t.traits->transfer ? 1ull : 0ull) << 16;
        bits |= (t.traits->reload_safe ? 1ull : 0ull) << 17;
        bits |= (t.traits->plain ? 1ull : 0ull) << 18;
        bits |= (t.traits->zero_valid ? 1ull : 0ull) << 19;
        verdict_u64(h, bits);
    }
    if (t.element) {
        hash_type_structural(h, *t.element, depth + 1);
    }
    if (t.error) {
        hash_type_structural(h, *t.error, depth + 1);
    }
    if (t.params) {
        verdict_u64(h, t.params->size());
        for (const auto& p : *t.params) {
            hash_type_structural(h, p, depth + 1);
        }
    }
}

void hash_ast_structural(Hasher& h, const Stmt& root) {
    struct ASTHasher {
        Hasher& h;
        void hash_e(const Expr& e) {
            verdict_u64(h, static_cast<uint64_t>(e.kind));
            verdict_field(h, e.text);
            verdict_field(h, e.link_name);
            verdict_field(h, e.type.name.str());
            verdict_field(h, e.cast_type->name.str());
            verdict_u64(h, static_cast<uint64_t>(e.literal));
            verdict_u64(h, static_cast<uint64_t>(e.inferred_capture ? 1 : 0));
            verdict_u64(h, static_cast<uint64_t>(e.mutable_place ? 1 : 0));
            hash_wide_const(h, e.constant);
            if (e.instance_call && e.instance_call->generic) {
                verdict_field(h, e.instance_call->generic->link_name);
                verdict_u64(h, e.instance_call->args.size());
                for (const auto& a : e.instance_call->args) {
                    verdict_field(h, a.name.str());
                }
            }
            verdict_u64(h, e.args.size());
            for (const auto& a : e.args) {
                if (a) {
                    hash_e(*a);
                }
            }
            verdict_u64(h, e.arms.size());
            for (const auto& arm : e.arms) {
                if (arm) {
                    if (arm->guard) {
                        hash_e(*arm->guard);
                    }
                    if (arm->expr) {
                        hash_e(*arm->expr);
                    }
                    if (arm->body) {
                        hash_s(*arm->body);
                    }
                }
            }
        }
        void hash_s(const Stmt& st) {
            verdict_u64(h, static_cast<uint64_t>(st.kind));
            verdict_u64(h, st.mutable_binding ? 1u : 0u);
            verdict_field(h, st.name.str());
            verdict_field(h, st.type.name.str());
            if (st.const_for) {
                verdict_u64(h, static_cast<uint64_t>(st.const_for->kind));
                verdict_field(h, st.const_for->param_name);
                verdict_field(h, st.const_for->target_type.name.str());
            }
            if (st.init) {
                hash_s(*st.init);
            }
            if (st.condition) {
                hash_e(*st.condition);
            }
            if (st.place) {
                hash_e(*st.place);
            }
            if (st.expr) {
                hash_e(*st.expr);
            }
            if (st.increment) {
                hash_s(*st.increment);
            }
            verdict_u64(h, st.statements.size());
            for (const auto& ch : st.statements) {
                if (ch) {
                    hash_s(*ch);
                }
            }
            if (st.body) {
                hash_s(*st.body);
            }
            if (st.otherwise) {
                hash_s(*st.otherwise);
            }
        }
    } walker{h};
    walker.hash_s(root);
}

void hash_receiver_view(Hasher& h, const ReceiverView& rv) {
    verdict_u64(h, rv.active ? 1u : 0u);
    verdict_u64(h, rv.entries.size());
    for (const auto& entry : rv.entries) {
        verdict_u64(h, entry.exclusive ? 1u : 0u);
        verdict_u64(h, entry.field_indices.size());
        for (const auto fi : entry.field_indices) {
            verdict_u64(h, fi);
        }
        verdict_u64(h, entry.field_names.size());
        for (const auto& fn : entry.field_names) {
            verdict_field(h, fn);
        }
    }
}

void hash_fn_contract(Hasher& h, const Function& f) {
    verdict_field(h, f.link_name);
    uint64_t flags = 0;
    flags |= (f.public_symbol ? 1ull : 0ull) << 0;
    flags |= (f.closure ? 1ull : 0ull) << 1;
    flags |= (f.never_result ? 1ull : 0ull) << 2;
    flags |= (f.unsafe_function ? 1ull : 0ull) << 3;
    flags |= (f.async_function ? 1ull : 0ull) << 4;
    flags |= (f.const_fn ? 1ull : 0ull) << 5;
    flags |= (f.fresh_loan ? 1ull : 0ull) << 6;
    flags |= (f.carried_view ? 1ull : 0ull) << 7;
    flags |= (f.linear_consumer ? 1ull : 0ull) << 8;
    flags |= (f.scope_body ? 1ull : 0ull) << 9;
    flags |= (f.receiver ? 1ull : 0ull) << 10;
    flags |= (f.receiver_view_written ? 1ull : 0ull) << 11;
    verdict_u64(h, flags);
    verdict_field(h, f.inline_hint);
    verdict_u64(h, static_cast<uint64_t>(f.abi));
    verdict_u64(h, static_cast<uint64_t>(f.c_abi));
    verdict_field(h, f.borrow_from);
    verdict_u64(h, f.borrow_source ? *f.borrow_source + 1 : 0);
    hash_store_plan(h, f.store_into);
    verdict_u64(h, f.store_result ? 1u : 0u);
    verdict_u64(h, f.replaces_parameters.size());
    for (const bool bit : f.replaces_parameters) {
        verdict_u64(h, bit ? 1u : 0u);
    }
    verdict_u64(h, f.receiver_view_entries.size());
    for (const auto& rve : f.receiver_view_entries) {
        verdict_field(h, rve);
    }
    hash_receiver_view(h, f.exported_receiver_view);
    hash_type_structural(h, f.result);
    verdict_u64(h, f.parameters.size());
    for (const auto& p : f.parameters) {
        verdict_field(h, p.name);
        verdict_u64(h, p.mutable_binding ? 1u : 0u);
        hash_type_structural(h, p.type);
    }
    verdict_u64(h, f.generics.size());
    for (const auto& gp : f.generics) {
        verdict_field(h, gp.name);
        verdict_u64(h, gp.copy_bound ? 1u : 0u);
        verdict_u64(h, gp.plain_bound ? 1u : 0u);
        verdict_u64(h, gp.share_bound ? 1u : 0u);
        verdict_u64(h, gp.transfer_bound ? 1u : 0u);
        verdict_u64(h, gp.reload_safe_bound ? 1u : 0u);
        verdict_u64(h, gp.record_bound ? 1u : 0u);
        verdict_u64(h, gp.enum_bound ? 1u : 0u);
        verdict_u64(h, gp.const_type ? 1u : 0u);
        if (gp.const_type) {
            hash_type_structural(h, *gp.const_type);
        }
        verdict_u64(h, gp.interfaces.size());
        for (const auto& [iu, iface] : gp.interfaces) {
            (void)iu;
            if (iface) {
                verdict_field(h, iface->module_name);
                verdict_field(h, iface->name);
            }
        }
        if (gp.fn_signature) {
            hash_type_structural(h, *gp.fn_signature);
        }
    }
}

void hash_fn_source_or_ast(const Program& program, size_t unit, const Function& f, Hasher& h) {
    bool hashed_source = false;
    if (unit < program.units.size() && program.units[unit]->source && f.span.start < f.span.end &&
        f.span.end <= program.units[unit]->source->text.size() && !f.closure) {
        verdict_field(h, std::string_view(program.units[unit]->source->text)
                             .substr(f.span.start, f.span.end - f.span.start));
        hashed_source = true;
    }
    if (!hashed_source && f.body) {
        hash_ast_structural(h, *f.body);
    }
    verdict_u64(h, f.closure_captures.size());
    for (const auto& cap : f.closure_captures) {
        verdict_field(h, cap.name);
        verdict_u64(h, (cap.moved ? 1u : 0u) | (cap.consumed ? 2u : 0u));
        for (const auto& m : cap.methods) {
            verdict_field(h, m);
        }
    }
    for (const auto& mv : f.closure_moves) {
        verdict_field(h, mv);
    }
}

void hash_layout_and_caps(const Program& program, Hasher& h, const Type& t,
                          std::unordered_set<std::string>& seen_nominals, int depth = 0) {
    if (depth > 32) {
        return;
    }
    hash_type_structural(h, t, depth);
    if (CanQueryStorageLayout(program, t, depth)) {
        const StorageLayout lay = storage_layout(program, t);
        verdict_u64(h, lay.size);
        verdict_u64(h, lay.align);
    }
    if (t.form == Type::Named && !t.name.empty()) {
        const std::string key = t.name.str();
        if (seen_nominals.insert(key).second) {
            if (program.nominal_layouts) {
                if (const auto lit = program.nominal_layouts->find(t.name);
                    lit != program.nominal_layouts->end()) {
                    verdict_u64(h, lit->second.size);
                    verdict_u64(h, lit->second.align);
                }
            }
            if (program.structures) {
                if (const auto sit = program.structures->find(t.name);
                    sit != program.structures->end()) {
                    const Structure& st = *sit->second;
                    uint64_t sflags = 0;
                    sflags |= (st.c_layout ? 1ull : 0ull) << 0;
                    sflags |= (st.c_union ? 1ull : 0ull) << 1;
                    sflags |= (st.ref_struct ? 1ull : 0ull) << 2;
                    sflags |= (st.linear ? 1ull : 0ull) << 3;
                    sflags |= (st.tuple ? 1ull : 0ull) << 4;
                    sflags |= (st.distinct ? 1ull : 0ull) << 5;
                    sflags |= (st.c_enum ? 1ull : 0ull) << 6;
                    sflags |= (st.c_opaque ? 1ull : 0ull) << 7;
                    sflags |= (st.closure_mutable ? 1ull : 0ull) << 8;
                    sflags |= (st.closure_once ? 1ull : 0ull) << 9;
                    sflags |= (st.unsafe_share ? 1ull : 0ull) << 10;
                    sflags |= (st.unsafe_transfer ? 1ull : 0ull) << 11;
                    sflags |= (st.unsafe_reload_safe ? 1ull : 0ull) << 12;
                    sflags |= (st.promised_copy ? 1ull : 0ull) << 13;
                    sflags |= (st.promised_plain ? 1ull : 0ull) << 14;
                    sflags |= (st.not_copy ? 1ull : 0ull) << 15;
                    verdict_u64(h, sflags);
                    verdict_u64(h, st.fields.size());
                    for (const auto& field : st.fields) {
                        verdict_field(h, field.name);
                        hash_layout_and_caps(program, h, field.type, seen_nominals, depth + 1);
                    }
                    verdict_u64(h, st.async_slots.size());
                    verdict_u64(h, st.async_states);
                }
            }
            if (program.enumerations) {
                if (const auto eit = program.enumerations->find(t.name);
                    eit != program.enumerations->end()) {
                    const Enumeration& en = *eit->second;
                    verdict_u64(h, en.variants.size());
                    for (const auto& var : en.variants) {
                        verdict_field(h, var.name);
                        verdict_u64(h, var.fields.size());
                        for (const auto& field : var.fields) {
                            verdict_field(h, field.name);
                            hash_layout_and_caps(program, h, field.type, seen_nominals, depth + 1);
                        }
                    }
                }
            }
        }
    }
    if (t.element) {
        hash_layout_and_caps(program, h, *t.element, seen_nominals, depth + 1);
    }
    if (t.error) {
        hash_layout_and_caps(program, h, *t.error, seen_nominals, depth + 1);
    }
    if (t.params) {
        for (const auto& p : *t.params) {
            hash_layout_and_caps(program, h, p, seen_nominals, depth + 1);
        }
    }
}

void hash_conformance_for(const Program& program, const Interface& iface, const Type& target,
                          const std::unordered_map<std::string_view, size_t>& fn_unit_map,
                          Hasher& h) {
    verdict_field(h, iface.module_name);
    verdict_field(h, iface.name);
    std::vector<std::string> candidate_keys;
    candidate_keys.push_back(target.name.str());
    if (program.structures) {
        if (const auto sit = program.structures->find(target.name);
            sit != program.structures->end() && sit->second->instance_of) {
            candidate_keys.push_back(sit->second->instance_of->type.name.str());
        }
    }
    if (program.enumerations) {
        if (const auto eit = program.enumerations->find(target.name);
            eit != program.enumerations->end() && eit->second->instance_of) {
            candidate_keys.push_back(eit->second->instance_of->type.name.str());
        }
    }
    std::sort(candidate_keys.begin(), candidate_keys.end());
    candidate_keys.erase(std::unique(candidate_keys.begin(), candidate_keys.end()),
                         candidate_keys.end());

    for (const auto& ckey : candidate_keys) {
        const auto conf_it = program.conformances.find({&iface, ckey});
        verdict_u64(h, conf_it != program.conformances.end() ? 1u : 0u);
        if (const auto at_it = program.associated_types.find({&iface, ckey});
            at_it != program.associated_types.end()) {
            verdict_u64(h, at_it->second.size());
            for (const auto& [aname, atype] : at_it->second) {
                verdict_field(h, aname);
                hash_type_structural(h, atype);
            }
        }
        if (const auto ac_it = program.associated_consts.find({&iface, ckey});
            ac_it != program.associated_consts.end()) {
            verdict_u64(h, ac_it->second.size());
            for (const auto& [cname, cptr] : ac_it->second) {
                verdict_field(h, cname);
                if (cptr) {
                    verdict_field(h, cptr->link_name);
                    if (cptr->expr) {
                        hash_wide_const(h, cptr->expr->constant);
                    }
                }
            }
        }
        for (const auto& req : iface.requirements) {
            auto lo = program.conformance_methods.lower_bound(
                std::tuple<const Interface*, std::string, std::string, std::string>{&iface, ckey,
                                                                                    "", req.name});
            for (auto it = lo; it != program.conformance_methods.end() &&
                               std::get<0>(it->first) == &iface && std::get<1>(it->first) == ckey;
                 ++it) {
                if (std::get<3>(it->first) != req.name) {
                    continue;
                }
                verdict_field(h, std::get<2>(it->first));
                verdict_field(h, req.name);
                if (const Function* mf = it->second.first) {
                    hash_fn_contract(h, *mf);
                    const auto u_it = fn_unit_map.find(mf->link_name);
                    if (u_it != fn_unit_map.end()) {
                        hash_fn_source_or_ast(program, u_it->second, *mf, h);
                    }
                }
            }
        }
    }
}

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

    std::unordered_map<std::string_view, size_t> fn_unit_map;
    std::unordered_map<std::string_view, const Function*> non_inst_fn_map;
    for (size_t u = 0; u < program.units.size(); ++u) {
        for (const auto& fn : program.units[u]->module.functions) {
            fn_unit_map.emplace(fn.link_name, u);
            non_inst_fn_map.emplace(fn.link_name, &fn);
        }
        for (const auto& sfn : program.units[u]->module.synthesized_methods) {
            fn_unit_map.emplace(sfn->link_name, u);
            non_inst_fn_map.emplace(sfn->link_name, sfn.get());
        }
    }
    std::unordered_set<const Function*> instance_fn_set;
    instance_fn_set.reserve(result.instances.size());
    for (const auto& inst_fn : result.instances) {
        if (inst_fn) {
            instance_fn_set.insert(inst_fn.get());
        }
    }

    std::unordered_map<const Function*, Digest> tmpl_digest_cache;
    auto compute_tmpl_digest = [&](const Function& tmpl, size_t unit, bool is_poll) -> Digest {
        if (!is_poll) {
            if (const auto it = tmpl_digest_cache.find(&tmpl); it != tmpl_digest_cache.end()) {
                return it->second;
            }
        }
        Hasher h;
        h.update("iver-tmpl-1\n");
        verdict_u64(h, is_poll ? 1u : 0u);
        hash_fn_contract(h, tmpl);
        hash_fn_source_or_ast(program, unit, tmpl, h);
        const Digest d = h.digest();
        if (!is_poll) {
            tmpl_digest_cache.emplace(&tmpl, d);
        }
        return d;
    };

    std::vector<InstanceVerdictKeyInputs> key_inputs(n);

    for (size_t i = 0; i < n; ++i) {
        const auto& f = *result.instances[i];
        const Function* tmpl =
            i < inst.templates_.size() && inst.templates_[i] ? inst.templates_[i] : &f;
        const size_t tmpl_unit =
            i < inst.owners_.size() ? inst.owners_[i] : result.instance_units[i];
        static const std::vector<Type> empty_args;
        const auto& args = i < inst.args_of_.size() ? inst.args_of_[i] : empty_args;
        const bool is_poll = f.async_body != nullptr;

        auto& ki = key_inputs[i];
        ki.slot_digest = slot_key;
        ki.instance_id = tmpl->link_name + (is_poll ? "$poll(" : "(");
        for (size_t ai = 0; ai < args.size(); ++ai) {
            if (ai > 0) {
                ki.instance_id.push_back(',');
            }
            const std::string enc = encode_memo_type(program, args[ai]);
            ki.instance_id += enc.empty() ? args[ai].name.str() : enc;
        }
        ki.instance_id.push_back(')');

        // 1. Template fingerprint
        ki.template_digest = compute_tmpl_digest(*tmpl, tmpl_unit, is_poll);

        // 2. Canonical substitution + closure capture/body identity
        {
            Hasher h;
            h.update("iver-sub-1\n");
            verdict_u64(h, args.size());
            for (const auto& arg : args) {
                verdict_field(h, encode_memo_type(program, arg));
                hash_type_structural(h, arg);
                if (arg.form == Type::Named && program.structures) {
                    if (const auto sit = program.structures->find(arg.name);
                        sit != program.structures->end() && sit->second->closure) {
                        const Function& cf = *sit->second->closure;
                        verdict_u64(h, sit->second->closure_mutable ? 1u : 0u);
                        verdict_u64(h, sit->second->closure_once ? 1u : 0u);
                        hash_fn_contract(h, cf);
                        const auto cu_it = fn_unit_map.find(cf.link_name);
                        hash_fn_source_or_ast(
                            program, cu_it != fn_unit_map.end() ? cu_it->second : tmpl_unit, cf, h);
                    }
                }
            }
            ki.substitution_digest = h.digest();
        }

        // 3. Layout + Caps of value-held args, params, result, and nominal body references
        {
            Hasher h;
            h.update("iver-layout-1\n");
            std::unordered_set<std::string> seen_nominals;
            for (const auto& arg : args) {
                hash_layout_and_caps(program, h, arg, seen_nominals);
            }
            hash_layout_and_caps(program, h, f.result, seen_nominals);
            for (const auto& p : f.parameters) {
                hash_layout_and_caps(program, h, p.type, seen_nominals);
            }
            if (f.async_op) {
                hash_layout_and_caps(program, h, f.async_op->type, seen_nominals);
            }
            if (f.body) {
                struct NomVisit {
                    const Program& program;
                    Hasher& h;
                    std::unordered_set<std::string>& seen;
                    void operator()(const Expr& e) {
                        hash_layout_and_caps(program, h, e.type, seen);
                        if (e.kind == Expr::Cast) {
                            hash_layout_and_caps(program, h, e.cast_type, seen);
                        }
                    }
                    void operator()(const Stmt& st) {
                        hash_layout_and_caps(program, h, st.type, seen);
                    }
                } nv{program, h, seen_nominals};
                WalkStmt(*f.body, nv);
            }
            ki.layout_digest = h.digest();
        }

        // 4. Impl identities (interface conformances, assoc types/consts, dyn slots, impl calls)
        {
            Hasher h;
            h.update("iver-impl-1\n");
            for (size_t gi = 0; gi < tmpl->generics.size() && gi < args.size(); ++gi) {
                for (const auto& [iu, iface] : tmpl->generics[gi].interfaces) {
                    (void)iu;
                    if (iface) {
                        hash_conformance_for(program, *iface, args[gi], fn_unit_map, h);
                    }
                }
            }
            if (f.body) {
                struct ImplVisit {
                    const Program& program;
                    const std::unordered_map<std::string_view, size_t>& fn_unit_map;
                    const std::unordered_map<std::string_view, const Function*>& result_fns;
                    const std::unordered_map<std::string_view, const Function*>& non_inst_fns;
                    const std::unordered_set<const Function*>& instance_fns;
                    Hasher& h;
                    std::set<std::string> seen_links;
                    void operator()(const Expr& e) {
                        if (!e.link_name.empty() && e.kind != Expr::Cast &&
                            seen_links.insert(e.link_name.str()).second) {
                            verdict_field(h, e.link_name.str());
                            const Function* callee = nullptr;
                            if (const auto rfit = result_fns.find(e.link_name);
                                rfit != result_fns.end() && rfit->second) {
                                callee = rfit->second;
                            } else if (const auto nfit = non_inst_fns.find(e.link_name);
                                       nfit != non_inst_fns.end() && nfit->second) {
                                callee = nfit->second;
                            }
                            if (callee && !instance_fns.contains(callee)) {
                                hash_fn_contract(h, *callee);
                            }
                        }
                        if (e.kind == Expr::Cast && e.dyn_interface) {
                            verdict_field(h, e.dyn_interface->name);
                            for (const auto& slot : e.field_names) {
                                verdict_field(h, slot);
                            }
                            if (!e.args.empty() && e.args[0] && e.args[0]->type.element) {
                                hash_conformance_for(program, *e.dyn_interface,
                                                     *e.args[0]->type.element, fn_unit_map, h);
                            }
                        }
                    }
                    void operator()(const Stmt&) {}
                } iv{program, fn_unit_map, result.functions, non_inst_fn_map, instance_fn_set,
                     h,       {}};
                WalkStmt(*f.body, iv);
            }
            ki.impl_digest = h.digest();
        }

        // 5. Const generic args + constant array lengths / static_assert conditions
        {
            Hasher h;
            h.update("iver-const-1\n");
            for (size_t ai = 0; ai < args.size(); ++ai) {
                if (const_argument(args[ai])) {
                    verdict_u64(h, ai);
                    verdict_field(h, args[ai].name.str());
                    hash_wide(h, const_argument_value(args[ai]));
                }
            }
            if (f.body) {
                struct ConstVisit {
                    Hasher& h;
                    void operator()(const Expr& e) {
                        if (e.kind == Expr::Integer || e.kind == Expr::Boolean ||
                            (e.kind == Expr::PointerMethod && e.text == "static_assert")) {
                            verdict_field(h, e.text);
                            hash_wide_const(h, e.constant);
                        }
                        if (e.type.form == Type::Array) {
                            verdict_u64(h, e.type.length);
                        }
                    }
                    void operator()(const Stmt& st) {
                        if (st.type.form == Type::Array) {
                            verdict_u64(h, st.type.length);
                        }
                    }
                } cv{h};
                WalkStmt(*f.body, cv);
            }
            ki.const_digest = h.digest();
        }

        // 6. Receiver / result / borrow contract + async frame status
        {
            Hasher h;
            h.update("iver-recv-1\n");
            hash_type_structural(h, f.result);
            verdict_u64(h, f.parameters.size());
            for (const auto& p : f.parameters) {
                verdict_u64(h, p.mutable_binding ? 1u : 0u);
                hash_type_structural(h, p.type);
            }
            verdict_field(h, f.borrow_from);
            verdict_u64(h, f.borrow_source ? *f.borrow_source + 1 : 0);
            hash_store_plan(h, f.store_into);
            verdict_u64(h, f.store_result ? 1u : 0u);
            verdict_u64(h, f.linear_consumer ? 1u : 0u);
            verdict_u64(h, f.fresh_loan ? 1u : 0u);
            verdict_u64(h, f.carried_view ? 1u : 0u);
            hash_receiver_view(h, f.exported_receiver_view);
            verdict_u64(h, f.async_function ? 1u : 0u);
            verdict_field(h, f.async_op ? f.async_op->type.name.str() : std::string_view{});
            verdict_field(h, f.async_body ? f.async_body->link_name : std::string_view{});
            ki.receiver_result_digest = h.digest();
        }
    }

    // Strongly connected component condensation propagation (iterative Tarjan, reverse topo order).
    auto sort_dedup_digests = [](std::vector<Digest>& deps) {
        std::sort(deps.begin(), deps.end(), [](const Digest& a, const Digest& b) {
            return std::lexicographical_compare(a.begin(), a.end(), b.begin(), b.end());
        });
        deps.erase(std::unique(deps.begin(), deps.end(),
                               [](const Digest& a, const Digest& b) { return DigestEqual(a, b); }),
                   deps.end());
    };

    std::vector<int64_t> disc(n, -1);
    std::vector<int64_t> low(n, 0);
    std::vector<uint8_t> on_stack(n, 0);
    std::vector<size_t> tarjan_stack;
    tarjan_stack.reserve(n);
    std::vector<std::vector<size_t>> sccs;
    std::vector<size_t> scc_of(n, SIZE_MAX);
    struct TarjanFrame {
        size_t u;
        size_t next_edge;
    };
    std::vector<TarjanFrame> dfs;
    dfs.reserve(n);
    int64_t next_disc = 0;

    for (size_t root = 0; root < n; ++root) {
        if (disc[root] != -1) {
            continue;
        }
        disc[root] = low[root] = next_disc++;
        tarjan_stack.push_back(root);
        on_stack[root] = 1;
        dfs.push_back({root, 0});

        while (!dfs.empty()) {
            auto& top = dfs.back();
            const size_t u = top.u;
            const size_t deg = u < inst.callees_.size() ? inst.callees_[u].size() : 0;
            if (top.next_edge < deg) {
                const size_t c = inst.callees_[u][top.next_edge++];
                if (c >= n || c == u) {
                    continue;
                }
                if (disc[c] == -1) {
                    disc[c] = low[c] = next_disc++;
                    tarjan_stack.push_back(c);
                    on_stack[c] = 1;
                    dfs.push_back({c, 0});
                } else if (on_stack[c]) {
                    low[u] = std::min(low[u], disc[c]);
                }
                continue;
            }
            if (low[u] == disc[u]) {
                const size_t cid = sccs.size();
                sccs.emplace_back();
                auto& comp = sccs.back();
                while (true) {
                    const size_t w = tarjan_stack.back();
                    tarjan_stack.pop_back();
                    on_stack[w] = 0;
                    scc_of[w] = cid;
                    comp.push_back(w);
                    if (w == u) {
                        break;
                    }
                }
            }
            dfs.pop_back();
            if (!dfs.empty()) {
                low[dfs.back().u] = std::min(low[dfs.back().u], low[u]);
            }
        }
    }

    std::vector<Digest> final_keys(n);
    for (size_t cid = 0; cid < sccs.size(); ++cid) {
        const auto& comp = sccs[cid];
        for (const size_t u : comp) {
            if (u < inst.callees_.size()) {
                for (const size_t c : inst.callees_[u]) {
                    if (c < n && scc_of[c] != cid) {
                        key_inputs[u].dep_keys.push_back(final_keys[c]);
                    }
                }
                sort_dedup_digests(key_inputs[u].dep_keys);
            }
        }
        if (comp.size() == 1) {
            const size_t u = comp[0];
            final_keys[u] = key_inputs[u].combined_key(secret);
            continue;
        }
        std::vector<size_t> ordered = comp;
        std::sort(ordered.begin(), ordered.end(), [&](size_t a, size_t b) {
            return key_inputs[a].instance_id < key_inputs[b].instance_id;
        });
        Hasher h_scc(secret);
        h_scc.update("iver-scc-1\n");
        verdict_u64(h_scc, ordered.size());
        for (const size_t u : ordered) {
            const Digest base_u = key_inputs[u].combined_key(secret);
            verdict_field(h_scc, key_inputs[u].instance_id);
            h_scc.update(base_u.data(), base_u.size());
        }
        const Digest scc_digest = h_scc.digest();
        for (const size_t u : comp) {
            key_inputs[u].dep_keys.push_back(scc_digest);
            sort_dedup_digests(key_inputs[u].dep_keys);
            final_keys[u] = key_inputs[u].combined_key(secret);
        }
    }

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

void run_verdict_and_recheck(const Program& program, const Instantiator& inst,
                             const Partition& result, uint64_t* borrow_work = nullptr) {
    std::vector<uint8_t> need_recheck;
    std::optional<Digest> slot_key;
    std::optional<InstanceVerdictCache> next_cache;
    InstanceVerdictStats stats;
    std::vector<std::string> labels;
    evaluate_instance_verdicts(program, inst, result, need_recheck, slot_key, next_cache, stats,
                               labels);
    run_recheck_mode(program, result, need_recheck.empty() ? nullptr : &need_recheck, borrow_work);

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
    {
        std::lock_guard<std::mutex> lock(g_verdict_stats_mu);
        g_last_verdict_stats = stats;
    }
}
} // namespace

// HX1.4 (L1438): an instance error lands in the source of the unit that declares the generic
// (a std unit, another module); only the entry source is reported, so the diagnostics move
// there as the borrow check does (D202), or the build exits 1 with no diagnostic. Merged on
// success too, like check_borrows, so a diagnostic recorded without a Stop is not dropped.
void place_instances(const Program& program, Partition& result) {
    if (program.units.empty()) {
        place_instances_in(program, result);
        return;
    }
    with_merged_diagnostics(*program.units[0]->source, program.units,
                            [&] { place_instances_in(program, result); });
}

namespace {
void place_instances_in(const Program& program, Partition& result) {
    AstArenaScope arena_scope(ensure_arena(result).get());
    bool any = false;
    for (size_t u = 0; u < program.units.size(); ++u) {
        for (const auto& f : program.units[u]->module.functions) {
            if (!f.generics.empty() || (f.body && contains_const_for(*f.body))) {
                any = true;
                break;
            }
        }
        for (const auto& fp : program.units[u]->module.synthesized_methods) {
            if (!fp->generics.empty() || (fp->body && contains_const_for(*fp->body))) {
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
            if (!orig->generics.empty() || !orig->body || !contains_const_for(*orig->body)) {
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
                            [](const Type& t) { return type_mentions_any_parameter(t); })) {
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
                            [](const Type& t) { return type_mentions_any_parameter(t); })) {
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

ReachablePlan plan_reachable_instances(const Program& program, Partition& result,
                                       const ReachabilityOptions& opts,
                                       const SummaryReachMap* summary_reach) {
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
        plan.reach = compute_reachability(program, result, opts, expander, summary_reach);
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
    const SummaryReachMap* summary_reach, Instantiator& instantiator,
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
        collect_concrete_nominals(root_type, push_nominal);
    };
    push_type(f.result);
    for (const auto& p : f.parameters) {
        push_type(p.type);
    }
    if (f.async_op) {
        push_type(f.async_op->type);
    }
    if (f.summary_skipped) {
        if (summary_reach && program.body_summaries &&
            fn_unit < program.body_summaries->predict.size()) {
            const auto& pred = program.body_summaries->predict[fn_unit];
            const std::string pbytes(reinterpret_cast<const char*>(pred.data()), pred.size());
            if (const auto u_it = summary_reach->units.find(pbytes);
                u_it != summary_reach->units.end()) {
                if (const auto f_it = u_it->second.find(f.link_name); f_it != u_it->second.end()) {
                    for (const auto& nom : f_it->second.nominal_types) {
                        push_nominal(nom);
                    }
                }
            }
        }
    } else if (f.body) {
        walk_reach_stmt(*f.body, [](const Expr&) {}, push_type);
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

void finalize_reachable_instances(const Program& program, Partition& result, ReachablePlan& plan,
                                  const SummaryReachMap* summary_reach, uint64_t* borrow_work) {
    if (!plan.state || !plan.state->instantiator) {
        return;
    }
    AstArenaScope arena_scope(ensure_arena(result).get());
    auto finalize = [&] {
        auto& instantiator = *plan.state->instantiator;
        const size_t n_inst = result.instances.size();
        if (n_inst == 0) {
            run_recheck_mode(program, result, nullptr, borrow_work);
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
                                                   summary_reach, instantiator, seen_nominals,
                                                   roots);
                if (function->summary_skipped) {
                    if (program.body_summaries) {
                        if (const auto r_it =
                                program.body_summaries->replayed_fn_instance_calls.find(function);
                            r_it != program.body_summaries->replayed_fn_instance_calls.end()) {
                            for (const auto& call : r_it->second) {
                                if (call && call->generic && !call->generic->builtin) {
                                    roots.push_back(
                                        instantiator.Instantiate(call, call->generic->span, unit));
                                }
                            }
                        }
                        if (unit < program.body_summaries->replayed_instance_calls.size() &&
                            replayed_units.insert(unit).second) {
                            for (const auto& call :
                                 program.body_summaries->replayed_instance_calls[unit]) {
                                if (call && call->generic && !call->generic->builtin) {
                                    roots.push_back(
                                        instantiator.Instantiate(call, call->generic->span, unit));
                                }
                            }
                        }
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
                    summary_reach, instantiator, seen_nominals, roots);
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

bool materialize_partition_memo(const Program& program, const PartitionMemo& memo,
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
        Instantiator instantiator(program, result, CurrentInstanceCounters(), true);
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
                        program, result, CurrentInstanceCounters(), true, true);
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
        {
            InstanceVerdictStats memo_stats;
            memo_stats.total_instances = result.instances.size();
            memo_stats.reused_count = result.instances.size();
            memo_stats.cache_loaded = true;
            std::lock_guard<std::mutex> lock(g_verdict_stats_mu);
            g_last_verdict_stats = memo_stats;
        }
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

InstanceVerdictStats last_instance_verdict_stats() {
    std::lock_guard<std::mutex> lock(g_verdict_stats_mu);
    return g_last_verdict_stats;
}
} // namespace crux
