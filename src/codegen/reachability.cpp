#include "codegen/reachability.hpp"

#include "codegen/cgu.hpp"
#include "model/link_name.h"
#include "platform/environment.h"
#include "model/summary_stale.h"
#include "model/statement_queries.h"
#include "base/digest.h"
#include "typed_walk.hpp"

#include <algorithm>
#include <set>
#include <stdexcept>

namespace crux {
namespace {
std::string digest_bytes(const Digest& d) {
    return {reinterpret_cast<const char*>(d.data()), d.size()};
}

template <class OnName> bool collect_concrete_nominals_impl(const Type& t, OnName&& on_name) {
    // Fast-path primitive leaf types (i32, u64, bool, void, ...): never in structures/enumerations.
    if (t.form == Type::Named && !t.element && !t.error && !t.params) {
        const std::string_view sv = t.name.str();
        if (sv.empty() || (sv[0] != '(' && sv.find('.') == std::string_view::npos)) {
            return false;
        }
        if (!(t.traits && t.traits->parametric)) {
            on_name(sv);
            return false;
        }
        return true;
    }
    bool parametric = t.form == Type::Parameter || (t.traits && t.traits->parametric) ||
                      (t.form == Type::Array && t.length_expr != nullptr);
    if (t.element && collect_concrete_nominals_impl(*t.element, on_name)) {
        parametric = true;
    }
    if (t.error && collect_concrete_nominals_impl(*t.error, on_name)) {
        parametric = true;
    }
    if (t.params) {
        for (const auto& p : *t.params) {
            if (collect_concrete_nominals_impl(p, on_name)) {
                parametric = true;
            }
        }
    }
    if (!parametric && t.form == Type::Named && !t.name.empty() && t.name != "void") {
        on_name(std::string_view(t.name.str()));
    }
    return parametric;
}

template <class OnFn>
void for_each_dyn_conformance_method(const Program& program, const Expr& e, OnFn&& on_fn) {
    if (e.kind != Expr::Cast || !e.dyn_interface || e.args.empty() || !e.args[0] ||
        !e.args[0]->type.element) {
        return;
    }
    const Type& concrete = *e.args[0]->type.element;
    if (concrete.form != Type::Named || type_mentions_any_parameter(concrete)) {
        return;
    }
    std::string_view key = concrete.name.str();
    if (program.structures) {
        if (const auto s = program.structures->find(concrete.name);
            s != program.structures->end() && s->second->instance_of) {
            key = s->second->instance_of->type.name.str();
        }
    }
    if (program.enumerations) {
        if (const auto en = program.enumerations->find(concrete.name);
            en != program.enumerations->end() && en->second->instance_of) {
            key = en->second->instance_of->type.name.str();
        }
    }
    const std::string lookup_key(key);
    for (const auto& req : e.dyn_interface->requirements) {
        const auto met =
            program.conformance_methods.find({e.dyn_interface, lookup_key, "", req.name});
        if (met != program.conformance_methods.end() && met->second.first &&
            met->second.first->generics.empty()) {
            on_fn(met->second.first);
        }
    }
}

} // namespace

using typed_walk::walk_reach_expr_impl;
using typed_walk::walk_reach_stmt_impl;

bool reachability_enabled(const ReachabilityOptions& opts) {
    if (opts.disabled) {
        return false;
    }
    const auto raw = EnvironmentValue("AGNI_INTERNAL_REACHABILITY");
    return !raw || *raw != "off";
}

bool type_mentions_any_parameter(const Type& t) {
    return t.form == Type::Parameter || (t.traits && t.traits->parametric) ||
           (t.form == Type::Array && t.length_expr != nullptr) ||
           (t.element && type_mentions_any_parameter(*t.element)) ||
           (t.error && type_mentions_any_parameter(*t.error)) ||
           (t.params && std::ranges::any_of(*t.params, [](const Type& p) {
                return type_mentions_any_parameter(p);
            }));
}

void collect_concrete_nominals(const Type& t,
                               const std::function<void(std::string_view)>& on_name) {
    collect_concrete_nominals_impl(t, on_name);
}

void walk_reach_expr(const Expr& e, const std::function<void(const Expr&)>& on_expr,
                     const std::function<void(const Type&)>& on_type) {
    walk_reach_expr_impl(
        e, on_expr, [&](const Stmt& s) { walk_reach_stmt_impl(s, on_expr, on_type); }, on_type);
}

void walk_reach_stmt(const Stmt& s, const std::function<void(const Expr&)>& on_expr,
                     const std::function<void(const Type&)>& on_type) {
    walk_reach_stmt_impl(s, on_expr, on_type);
}

SummaryFunctionReach extract_function_reach(const Program& program, const Function& f) {
    SummaryFunctionReach out;
    out.link_name = f.link_name;
    std::set<std::string> callees;
    std::set<std::string, std::less<>> nominals;
    auto record_type = [&](const Type& root_type) {
        collect_concrete_nominals_impl(root_type, [&](std::string_view name) {
            if (!nominals.contains(name)) {
                nominals.emplace(name);
            }
        });
    };
    auto record_link = [&](std::string_view link) {
        if (!link.empty()) {
            callees.emplace(link);
        }
    };
    record_type(f.result);
    for (const auto& p : f.parameters) {
        record_type(p.type);
    }
    if (f.async_op) {
        record_type(f.async_op->type);
    }
    if (f.async_poll) {
        record_link(f.async_poll->link_name);
    }
    if (f.async_body) {
        record_link(f.async_body->link_name);
    }
    auto on_expr = [&](const Expr& e) {
        if (!e.link_name.empty() && e.kind != Expr::Cast) {
            record_link(e.link_name);
        }
        if (e.kind == Expr::Cast &&
            (e.dyn_interface || e.type.interface_reference() || e.type.owned_closure())) {
            for (const auto& slot : e.field_names) {
                record_link(slot);
            }
            for_each_dyn_conformance_method(program, e,
                                            [&](const Function* m) { record_link(m->link_name); });
        }
    };
    if (f.body) {
        walk_reach_stmt_impl(*f.body, on_expr, record_type);
    }
    out.callees.assign(callees.begin(), callees.end());
    out.nominal_types.assign(nominals.begin(), nominals.end());
    return out;
}

const SummaryFunctionReach* ReachabilityReplay::Outgoing(size_t unit, const Function& fn) const {
    if (!edges || unit >= predictions.size()) {
        return nullptr;
    }
    const auto found = edges->units.find(digest_bytes(predictions[unit]));
    if (found == edges->units.end()) {
        return nullptr;
    }
    const auto entry = found->second.find(fn.link_name);
    return entry == found->second.end() ? nullptr : &entry->second;
}

std::span<const ReachabilityReplay::Call> ReachabilityReplay::FunctionCalls(const Function& fn) const {
    if (by_function) {
        if (const auto found = by_function->find(&fn); found != by_function->end()) {
            return found->second;
        }
    }
    return {};
}

Reachability compute_reachability(const Program& program, Partition& partition,
                                  const ReachabilityOptions& opts,
                                  const ReachabilityExpander& expander,
                                  const ReachabilityReplay& replay) {
    Reachability reach;
    if (!reachability_enabled(opts)) {
        reach.pruned = false;
        return reach;
    }
    reach.pruned = true;
    if (program.units.empty()) {
        return reach;
    }

    std::unordered_map<const Function*, size_t> fn_unit;
    size_t est_fns = 0;
    for (const auto& u : program.units) {
        est_fns += u->module.functions.size() + u->module.synthesized_methods.size();
    }
    fn_unit.reserve(est_fns);
    reach.reachable_functions.reserve(est_fns);
    std::vector<std::unordered_map<std::string_view, const Function*>> unit_extern_fns(
        program.units.size());
    std::vector<std::unordered_map<std::string_view, const GlobalDeclaration*>> unit_extern_globals(
        program.units.size());
    for (size_t u = 0; u < program.units.size(); ++u) {
        for (const auto& f : program.units[u]->module.functions) {
            fn_unit.emplace(&f, u);
            if (f.c_abi == Function::CAbi::Extern && !f.link_name.empty()) {
                unit_extern_fns[u].emplace(f.link_name, &f);
            }
            if (f.async_poll) {
                fn_unit.emplace(f.async_poll, u);
            }
        }
        for (const auto& fp : program.units[u]->module.synthesized_methods) {
            fn_unit.emplace(fp.get(), u);
            if (fp->async_poll) {
                fn_unit.emplace(fp->async_poll, u);
            }
        }
        for (const auto& g : program.units[u]->module.globals) {
            if (g.c_extern) {
                const std::string_view sym =
                    g.link_name.empty() ? std::string_view(g.name) : std::string_view(g.link_name);
                if (!sym.empty()) {
                    unit_extern_globals[u].emplace(sym, &g);
                }
            }
        }
    }
    auto require_fn_unit = [&](const Function* f) -> size_t {
        const auto it = fn_unit.find(f);
        if (it == fn_unit.end()) {
            throw std::runtime_error(
                "internal compiler error: missing declaring unit for reachable function '" +
                f->link_name + "'");
        }
        return it->second;
    };

    struct InstReq {
        std::shared_ptr<const InstanceCall> call;
        Span span;
        size_t span_unit;
    };

    std::vector<const Function*> fn_worklist;
    fn_worklist.reserve(std::min<size_t>(est_fns, 1024));
    std::vector<InstReq> inst_worklist;
    std::vector<std::string_view> nominal_worklist;
    nominal_worklist.reserve(256);
    std::unordered_set<const Constant*> seen_constants;
    std::unordered_set<std::string_view> seen_nominals;
    seen_nominals.reserve(256);
    std::unordered_set<std::string> seen_inst_keys;

    // For summary-eligible non-root units (dependencies/stdlib in per-unit non-library builds):
    // prune completely dead units (0 CGUs), but once a unit is live, retain all its non-generic
    // functions and statics stably so caller edits never churn CGU keys, reshuffle LPT buckets,
    // or trigger SummaryStale.
    const bool summary_eligible_units =
        !opts.whole_program && !opts.library && opts.fuzz_target.empty();
    std::vector<uint8_t> unit_expanded(program.units.size(), 0);
    std::vector<uint8_t> replayed_unit_insts(program.units.size(), 0);
    std::function<void(size_t)> mark_unit_live_if_summary_eligible;

    std::function<void(const Type&)> mark_type;
    auto mark_fn = [&](const Function* f) {
        if (!f || f->builtin || !f->generics.empty() || f->instance) {
            return;
        }
        if (f->c_abi == Function::CAbi::Extern) {
            if (reach.reachable_extern_functions.insert(f).second) {
                mark_type(f->result);
                for (const auto& p : f->parameters) {
                    mark_type(p.type);
                }
            }
            return;
        }
        const size_t u = require_fn_unit(f);
        if (reach.reachable_functions.insert(f).second) {
            fn_worklist.push_back(f);
            mark_unit_live_if_summary_eligible(u);
        }
    };

    auto mark_nominal_name = [&](std::string_view name) {
        if (!name.empty() && name != "void" && seen_nominals.insert(name).second) {
            nominal_worklist.push_back(name);
        }
    };

    mark_type = [&](const Type& root_type) {
        collect_concrete_nominals_impl(root_type, mark_nominal_name);
    };

    auto queue_instance = [&](const std::shared_ptr<const InstanceCall>& call, Span span,
                              size_t span_unit) {
        if (!call || !call->generic || call->generic->builtin) {
            return;
        }
        for (const auto& arg : call->args) {
            if (type_mentions_any_parameter(arg)) {
                return;
            }
        }
        const std::string link = instance_link_name(call->generic->link_name, call->args);
        if (seen_inst_keys.insert(link).second) {
            inst_worklist.push_back({call, span, span_unit});
        }
    };

    size_t active_unit = 0;
    std::function<void(const Expr&)> walk_expr_node;
    std::function<void(const Constant*)> mark_constant = [&](const Constant* c) {
        if (!c || !seen_constants.insert(c).second) {
            return;
        }
        mark_type(c->type);
        if (c->expr) {
            walk_reach_expr_impl(
                *c->expr, walk_expr_node,
                [&](const Stmt& st) { walk_reach_stmt_impl(st, walk_expr_node, mark_type); },
                mark_type);
        }
    };

    std::function<void(const GlobalDeclaration*)> mark_static = [&](const GlobalDeclaration* g) {
        if (!g || !g->is_static) {
            return;
        }
        if (reach.reachable_statics.insert(g).second) {
            mark_type(g->type);
            if (g->initializer) {
                const size_t saved_unit = active_unit;
                active_unit = g->unit;
                walk_reach_expr_impl(
                    *g->initializer, walk_expr_node,
                    [&](const Stmt& st) { walk_reach_stmt_impl(st, walk_expr_node, mark_type); },
                    mark_type);
                active_unit = saved_unit;
            }
            mark_unit_live_if_summary_eligible(g->unit);
        }
    };

    mark_unit_live_if_summary_eligible = [&](size_t u) {
        if (!summary_eligible_units || u == 0 || u >= program.units.size() || unit_expanded[u]) {
            return;
        }
        unit_expanded[u] = true;
        const auto& mod = program.units[u]->module;
        for (const auto& uf : mod.functions) {
            if (uf.c_abi != Function::CAbi::Extern && uf.generics.empty() && !uf.test &&
                !uf.bench) {
                mark_fn(&uf);
            }
        }
        for (const auto& ufp : mod.synthesized_methods) {
            if (ufp->generics.empty()) {
                mark_fn(ufp.get());
            }
        }
        for (const auto& ug : mod.globals) {
            if (ug.is_static) {
                mark_static(&ug);
            }
        }
    };

    auto mark_link_name = [&](std::string_view link) {
        if (link.empty()) {
            return;
        }
        if (active_unit < unit_extern_fns.size()) {
            if (const auto ufit = unit_extern_fns[active_unit].find(link);
                ufit != unit_extern_fns[active_unit].end()) {
                mark_fn(ufit->second);
                return;
            }
        }
        if (const auto fit = partition.functions.find(link); fit != partition.functions.end()) {
            mark_fn(fit->second);
            return;
        }
        if (const auto sit = partition.statics.find(link); sit != partition.statics.end()) {
            mark_static(sit->second);
            return;
        }
        if (const auto cit = partition.constants.find(link); cit != partition.constants.end()) {
            mark_constant(cit->second);
            return;
        }
        if (active_unit < unit_extern_globals.size()) {
            if (const auto ugit = unit_extern_globals[active_unit].find(link);
                ugit != unit_extern_globals[active_unit].end()) {
                const GlobalDeclaration* g = ugit->second;
                if (reach.reachable_extern_globals.insert(g).second) {
                    mark_type(g->type);
                }
                return;
            }
        }
        if (const auto git = partition.foreign_globals.find(link);
            git != partition.foreign_globals.end()) {
            const GlobalDeclaration* g = git->second;
            if (reach.reachable_extern_globals.insert(g).second) {
                mark_type(g->type);
            }
            return;
        }
    };

    walk_expr_node = [&](const Expr& e) {
        if (e.instance_call && !e.instance_call->generic->builtin) {
            queue_instance(e.instance_call, e.span, active_unit);
        }
        if (!e.link_name.empty() && e.kind != Expr::Cast) {
            mark_link_name(e.link_name);
        }
        if (e.kind == Expr::Cast &&
            (e.dyn_interface || e.type.interface_reference() || e.type.owned_closure())) {
            for (const auto& slot : e.field_names) {
                mark_link_name(slot);
            }
            if (e.dyn_slot_calls) {
                for (const auto& call : *e.dyn_slot_calls) {
                    if (call) {
                        queue_instance(call, e.span, active_unit);
                    }
                }
            }
            for_each_dyn_conformance_method(program, e, [&](const Function* m) { mark_fn(m); });
        }
    };

    auto walk_function_body = [&](const Function& f, size_t unit_idx) {
        active_unit = unit_idx;
        mark_type(f.result);
        for (const auto& p : f.parameters) {
            mark_type(p.type);
        }
        if (f.async_op) {
            mark_type(f.async_op->type);
        }
        if (f.async_poll) {
            mark_fn(f.async_poll);
        }
        if (f.async_body) {
            mark_fn(f.async_body);
        }
        if (f.summary_skipped) {
            const auto* outgoing = replay.Outgoing(unit_idx, f);
            if (!outgoing) {
                throw SummaryStale{};
            }
            for (const auto& c : outgoing->callees) {
                mark_link_name(c);
            }
            for (const auto& t : outgoing->nominal_types) {
                mark_nominal_name(t);
            }
            auto queue_calls = [&](std::span<const ReachabilityReplay::Call> calls) {
                for (const auto& call : calls) {
                    if (call && call->generic && !call->generic->builtin) {
                        queue_instance(call, call->generic->span, unit_idx);
                    }
                }
            };
            queue_calls(replay.FunctionCalls(f));
            if (!replayed_unit_insts[unit_idx] && unit_idx < replay.by_unit.size()) {
                replayed_unit_insts[unit_idx] = 1;
                queue_calls(replay.by_unit[unit_idx]);
            }
            return;
        }
        if (f.body) {
            walk_reach_stmt_impl(*f.body, walk_expr_node, mark_type);
        }
    };

    // --- Seed Roots ---
    const auto& root_pkg = program.units[0]->package_id;
    if (opts.is_exec && !opts.test_build && !opts.bench_build && opts.fuzz_target.empty()) {
        for (const auto& f : program.units[0]->module.functions) {
            if (f.name == "main") {
                mark_fn(&f);
            }
        }
    }
    if (!opts.fuzz_target.empty()) {
        if (const auto found = partition.functions.find(opts.fuzz_target);
            found != partition.functions.end()) {
            mark_fn(found->second);
        } else {
            for (const auto& f : program.units[0]->module.functions) {
                if (f.name == opts.fuzz_target || f.link_name == opts.fuzz_target) {
                    mark_fn(&f);
                }
            }
        }
    }
    for (size_t u = 0; u < program.units.size(); ++u) {
        const auto& unit = *program.units[u];
        const bool root_user_unit = !unit.shipped_std && unit.package_id == root_pkg;
        for (const auto& f : unit.module.functions) {
            if (f.c_abi == Function::CAbi::Export || f.panic_hook ||
                (root_user_unit &&
                 ((opts.test_build && (f.test || f.bench)) || (opts.bench_build && f.bench)))) {
                mark_fn(&f);
            }
        }
    }

    // --- Fixpoint Worklist ---
    size_t walked_instances = 0;
    while (!fn_worklist.empty() || !nominal_worklist.empty() || !inst_worklist.empty()) {
        while (!fn_worklist.empty()) {
            const Function* f = fn_worklist.back();
            fn_worklist.pop_back();
            const size_t unit_idx = require_fn_unit(f);
            const Function* walked = f;
            if (program.has_const_for && !f->summary_skipped && f->body &&
                ContainsConstFor(*f->body) && expander.expand_concrete) {
                const Function*& exp = reach.expanded_non_generic[f];
                if (!exp) {
                    exp = expander.expand_concrete(*f, unit_idx);
                    reach.reachable_functions.insert(exp);
                    fn_unit.emplace(exp, unit_idx);
                    if (partition.exported.contains(f)) {
                        partition.exported.insert(exp);
                    }
                    partition.functions[exp->link_name] = exp;
                    if (partition.cross_unit_inline) {
                        partition.function_units.emplace(exp, unit_idx);
                    }
                }
                walked = exp;
            }
            walk_function_body(*walked, unit_idx);
        }
        while (!nominal_worklist.empty()) {
            const std::string_view name = nominal_worklist.back();
            nominal_worklist.pop_back();
            if (program.structures) {
                if (const auto s_it = program.structures->find(name);
                    s_it != program.structures->end()) {
                    const Structure* s = s_it->second;
                    if (s->destructor) {
                        mark_fn(s->destructor);
                    }
                    if (s->instance_of && s->instance_of->destructor && !s->poisoned &&
                        std::ranges::none_of(s->instance_args, type_mentions_any_parameter)) {
                        if (reach.reachable_generic_destructors.emplace(name).second) {
                            auto call = std::make_shared<InstanceCall>();
                            call->generic = s->instance_of->destructor;
                            call->args = s->instance_args;
                            const size_t u = require_fn_unit(call->generic);
                            queue_instance(call, call->generic->span, u);
                        }
                    }
                    if (s->closure) {
                        if (s->closure->generics.empty()) {
                            mark_fn(s->closure);
                        } else if (s->instance_of && s->instance_of->closure &&
                                   std::ranges::none_of(s->instance_args,
                                                        type_mentions_any_parameter)) {
                            auto call = std::make_shared<InstanceCall>();
                            call->generic = s->instance_of->closure;
                            call->args = s->instance_args;
                            const size_t u = require_fn_unit(call->generic);
                            queue_instance(call, call->generic->span, u);
                        }
                    }
                    for (const auto& field : s->fields) {
                        mark_type(field.type);
                    }
                    for (const auto& arg : s->instance_args) {
                        mark_type(arg);
                    }
                    continue;
                }
            }
            if (program.enumerations) {
                if (const auto e_it = program.enumerations->find(name);
                    e_it != program.enumerations->end()) {
                    const Enumeration* en = e_it->second;
                    if (en->destructor) {
                        mark_fn(en->destructor);
                    }
                    if (en->instance_of && en->instance_of->destructor && !en->poisoned &&
                        std::ranges::none_of(en->instance_args, type_mentions_any_parameter)) {
                        if (reach.reachable_generic_destructors.emplace(name).second) {
                            auto call = std::make_shared<InstanceCall>();
                            call->generic = en->instance_of->destructor;
                            call->args = en->instance_args;
                            const size_t u = require_fn_unit(call->generic);
                            queue_instance(call, call->generic->span, u);
                        }
                    }
                    if (en->repr_type) {
                        mark_type(*en->repr_type);
                    }
                    for (const auto& variant : en->variants) {
                        for (const auto& field : variant.fields) {
                            mark_type(field.type);
                        }
                    }
                    for (const auto& arg : en->instance_args) {
                        mark_type(arg);
                    }
                }
            }
        }
        if (!inst_worklist.empty()) {
            const InstReq req = std::move(inst_worklist.back());
            inst_worklist.pop_back();
            if (expander.instantiate) {
                expander.instantiate(req.call, req.span, req.span_unit);
            }
            while (walked_instances < partition.instances.size()) {
                const size_t idx = walked_instances++;
                const size_t inst_unit =
                    idx < partition.instance_units.size() ? partition.instance_units[idx] : 0;
                walk_function_body(*partition.instances[idx], inst_unit);
            }
        }
    }
    return reach;
}
} // namespace crux
