#include "borrow/receiver_views.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "codegen/pool.hpp"
#include "diagnostics/recovery.h"
#include "language/lang_items.h"
#include "model/ast.h"
#include "model/declarations.h"
#include "model/function.h"
#include "model/program.h"
#include "model/type.h"
#include "model/unit.h"
#include "source/source_file.h"
#include "source/span.h"

namespace crux::borrow_internal {

namespace {
bool same_package_units(const Program& program, size_t unit_a, size_t unit_b) {
    return unit_a < program.units.size() && unit_b < program.units.size() &&
           program.units[unit_a] && program.units[unit_b] &&
           same_package(*program.units[unit_a], *program.units[unit_b]);
}

const Structure* rv_lookup_struct(const Program& program, const Type& type) {
    if (!program.structures || type.form != Type::Named) {
        return nullptr;
    }
    const std::string& full = type.name.str();
    if (const auto found = program.structures->find(full); found != program.structures->end()) {
        return found->second;
    }
    if (const size_t lt = full.find('<'); lt != std::string::npos) {
        if (const auto found = program.structures->find(std::string_view(full).substr(0, lt));
            found != program.structures->end()) {
            return found->second;
        }
    }
    return nullptr;
}

bool rv_eligible_method(const Program& program, const Function& f, const Structure*& out_struct) {
    out_struct = nullptr;
    if (!f.body || f.summary_skipped || f.lazy_body.end > f.lazy_body.start || f.placeholder ||
        f.partial_body || f.default_body_template || !f.receiver || f.parameters.empty() ||
        !f.parameters[0].type.reference() || !f.parameters[0].type.element ||
        f.c_abi != Function::CAbi::None || !f.destructor_target.empty() || f.closure ||
        f.async_function || f.fresh_loan || f.carried_view || f.foreign_symbol || f.foreign_table ||
        f.store_into) {
        return false;
    }
    const Structure* st = rv_lookup_struct(program, *f.parameters[0].type.element);
    if (!st || st->c_union || st->c_opaque || st->c_enum || st->ref_struct) {
        return false;
    }
    out_struct = st;
    return true;
}

bool rv_merge_entry(std::vector<ReceiverViewEntry>& entries, const ReceiverViewEntry& entry) {
    for (const auto& existing : entries) {
        if (existing.field_indices.size() <= entry.field_indices.size() &&
            std::equal(existing.field_indices.begin(), existing.field_indices.end(),
                       entry.field_indices.begin()) &&
            (existing.exclusive || !entry.exclusive)) {
            return false;
        }
    }
    bool merged = false;
    bool changed = false;
    size_t out = 0;
    for (size_t i = 0; i < entries.size(); ++i) {
        auto& existing = entries[i];
        if (existing.field_indices == entry.field_indices) {
            if (entry.exclusive && !existing.exclusive) {
                existing.exclusive = true;
                changed = true;
            }
            if (out != i) {
                entries[out] = std::move(existing);
            }
            ++out;
            merged = true;
            continue;
        }
        if (entry.field_indices.size() < existing.field_indices.size() &&
            std::equal(entry.field_indices.begin(), entry.field_indices.end(),
                       existing.field_indices.begin()) &&
            (entry.exclusive || !existing.exclusive)) {
            changed = true;
            continue;
        }
        if (out != i) {
            entries[out] = std::move(existing);
        }
        ++out;
    }
    entries.resize(out);
    if (!merged) {
        entries.push_back(entry);
        changed = true;
    }
    return changed;
}

bool rv_covered_by(const ReceiverView& written, const ReceiverViewEntry& used) {
    for (const auto& allow : written.entries) {
        if (allow.field_indices.size() <= used.field_indices.size() &&
            std::equal(allow.field_indices.begin(), allow.field_indices.end(),
                       used.field_indices.begin()) &&
            (allow.exclusive || !used.exclusive)) {
            return true;
        }
    }
    return false;
}

std::string rv_format_field(const Structure* root, const std::vector<size_t>& path) {
    std::string out;
    const Structure* cur = root;
    for (size_t idx : path) {
        if (!cur || idx >= cur->fields.size()) {
            return out.empty() ? "?" : out;
        }
        if (!out.empty()) {
            out += '.';
        }
        out += cur->fields[idx].name;
        cur = nullptr; // only resolve deeper if needed; field_indices below root
    }
    return out;
}

std::string rv_format_entry_names(const Program& program, const Structure* root,
                                  const ReceiverViewEntry& entry) {
    if (!entry.field_names.empty()) {
        std::string out;
        for (const auto& n : entry.field_names) {
            if (!out.empty()) {
                out += '.';
            }
            out += n;
        }
        return out;
    }
    std::string out;
    const Structure* cur = root;
    for (size_t idx : entry.field_indices) {
        if (!cur || idx >= cur->fields.size()) {
            return out.empty() ? rv_format_field(root, entry.field_indices) : out;
        }
        if (!out.empty()) {
            out += '.';
        }
        out += cur->fields[idx].name;
        cur = rv_lookup_struct(program, cur->fields[idx].type);
    }
    return out;
}

struct RvSelfInfo {
    bool whole = false;
    Span whole_span{};
    std::vector<ReceiverViewEntry> entries;
    std::vector<std::pair<const Function*, Span>> edges;
};

struct RvMethodWalk {
    const Program& program;
    const ReceiverViewLookup& lookup;
    const Structure* st;
    size_t unit_idx;
    int self_sym;
    RvSelfInfo info;
    std::vector<size_t> rev_scratch;
    std::vector<size_t> chain_scratch;

    bool extract_member_chain(const Expr& e, std::vector<size_t>& out_indices) {
        rev_scratch.clear();
        const Expr* at = &e;
        while (at->kind == Expr::Member) {
            if (!at->is_place || at->union_member || at->field_indices.empty() ||
                at->args.empty() || !at->args[0]) {
                return false;
            }
            rev_scratch.push_back(at->field_indices[0]);
            at = at->args[0].get();
        }
        if (at->kind != Expr::Dereference || at->args.size() != 1 || !at->args[0] ||
            at->args[0]->kind != Expr::Name || at->args[0]->symbol != self_sym ||
            !at->args[0]->link_name.empty()) {
            return false;
        }
        out_indices.assign(rev_scratch.rbegin(), rev_scratch.rend());
        const Structure* cur = st;
        for (size_t k = 0; k < out_indices.size(); ++k) {
            if (!cur || cur->c_union || out_indices[k] >= cur->fields.size()) {
                return false;
            }
            if (k + 1 < out_indices.size()) {
                cur = rv_lookup_struct(program, cur->fields[out_indices[k]].type);
            }
        }
        return !out_indices.empty();
    }

    bool is_whole_self_receiver(const Expr& arg) const {
        const Expr* p = &arg;
        if (p->kind == Expr::Borrow || p->kind == Expr::Move) {
            if (p->args.size() != 1 || !p->args[0]) {
                return false;
            }
            p = p->args[0].get();
        }
        if (p->kind == Expr::Dereference && p->args.size() == 1 && p->args[0]) {
            p = p->args[0].get();
        }
        return p->kind == Expr::Name && p->symbol == self_sym && p->link_name.empty();
    }

    void mark_whole(Span sp) {
        if (!info.whole) {
            info.whole = true;
            info.whole_span = sp;
        }
    }

    void walk_expr(const Expr& e, bool exclusive_ctx) {
        if (e.kind == Expr::Member) {
            chain_scratch.clear();
            if (extract_member_chain(e, chain_scratch)) {
                ReceiverViewEntry entry;
                entry.field_indices = chain_scratch;
                entry.exclusive = exclusive_ctx;
                entry.span = e.span;
                rv_merge_entry(info.entries, entry);
                return;
            }
        }
        switch (e.kind) {
        case Expr::Name:
            if (e.symbol == self_sym && e.link_name.empty()) {
                mark_whole(e.span);
            }
            return;
        case Expr::Borrow: {
            const bool mut = e.type.form == Type::MutableReference;
            if (!e.args.empty() && e.args[0]) {
                walk_expr(*e.args[0], mut);
            }
            return;
        }
        case Expr::RawAddress: {
            const bool mut = e.type.form == Type::Pointer;
            if (!e.args.empty() && e.args[0]) {
                walk_expr(*e.args[0], mut);
            }
            return;
        }
        case Expr::Subslice:
            if (!e.args.empty() && e.args[0]) {
                walk_expr(*e.args[0], e.type.form == Type::MutableReference);
            }
            for (size_t ai = 1; ai < e.args.size(); ++ai) {
                if (e.args[ai]) {
                    walk_expr(*e.args[ai], false);
                }
            }
            return;
        case Expr::Move:
            if (!e.args.empty() && e.args[0]) {
                walk_expr(*e.args[0], true);
            }
            return;
        case Expr::Index:
            if (!e.args.empty() && e.args[0]) {
                walk_expr(*e.args[0], exclusive_ctx);
            }
            for (size_t ai = 1; ai < e.args.size(); ++ai) {
                if (e.args[ai]) {
                    walk_expr(*e.args[ai], false);
                }
            }
            return;
        case Expr::Call: {
            size_t start_arg = 0;
            if (e.dyn_slot == -1 && !e.args.empty() && e.args[0] &&
                is_whole_self_receiver(*e.args[0])) {
                const Function* callee = nullptr;
                size_t callee_unit = SIZE_MAX;
                if (e.instance_call && e.instance_call->generic) {
                    callee = e.instance_call->generic;
                    if (const auto u = lookup.unit_of.find(callee); u != lookup.unit_of.end()) {
                        callee_unit = u->second;
                    }
                } else if (!e.link_name.empty()) {
                    if (const auto it = lookup.by_link.find(e.link_name);
                        it != lookup.by_link.end()) {
                        callee_unit = it->second.first;
                        callee = it->second.second;
                    }
                }
                const Structure* callee_st = nullptr;
                if (callee && callee->receiver && !callee->parameters.empty() &&
                    callee->parameters[0].type.reference() && callee->parameters[0].type.element) {
                    callee_st = rv_lookup_struct(program, *callee->parameters[0].type.element);
                }
                if (callee && callee_st == st) {
                    start_arg = 1;
                    if (same_package_units(program, callee_unit, unit_idx)) {
                        info.edges.emplace_back(callee, e.span);
                    } else if (callee->exported_receiver_view.active) {
                        for (auto ce : callee->exported_receiver_view.entries) {
                            ce.span = e.span;
                            rv_merge_entry(info.entries, ce);
                        }
                    } else {
                        mark_whole(e.span);
                    }
                }
            }
            for (size_t ai = start_arg; ai < e.args.size(); ++ai) {
                if (e.args[ai]) {
                    walk_expr(*e.args[ai], e.args[ai]->type.form == Type::MutableReference);
                }
            }
            for (const auto& arm : e.arms) {
                if (arm->guard) {
                    walk_expr(*arm->guard, false);
                }
                if (arm->body) {
                    walk_stmt(*arm->body);
                }
                if (arm->expr) {
                    walk_expr(*arm->expr, false);
                }
            }
            return;
        }
        case Expr::Member:
        case Expr::Dereference:
            if (!e.args.empty() && e.args[0]) {
                walk_expr(*e.args[0], exclusive_ctx);
            }
            return;
        default:
            for (const auto& a : e.args) {
                if (a) {
                    walk_expr(*a, false);
                }
            }
            for (const auto& arm : e.arms) {
                if (arm->guard) {
                    walk_expr(*arm->guard, false);
                }
                if (arm->body) {
                    walk_stmt(*arm->body);
                }
                if (arm->expr) {
                    walk_expr(*arm->expr, false);
                }
            }
            return;
        }
    }

    void walk_stmt(const Stmt& s) {
        if (s.kind == Stmt::Assign) {
            if (s.place) {
                walk_expr(*s.place, true);
            }
            if (s.expr) {
                walk_expr(*s.expr, false);
            }
        } else {
            if (s.condition) {
                walk_expr(*s.condition, false);
            }
            if (s.place) {
                walk_expr(*s.place, false);
            }
            if (s.expr) {
                walk_expr(*s.expr, false);
            }
        }
        for (const auto& child : s.statements) {
            if (child) {
                walk_stmt(*child);
            }
        }
        if (s.body) {
            walk_stmt(*s.body);
        }
        if (s.otherwise) {
            walk_stmt(*s.otherwise);
        }
        if (s.init) {
            walk_stmt(*s.init);
        }
        if (s.increment) {
            walk_stmt(*s.increment);
        }
    }
};

} // namespace
// L-OWN.8: unified call-site receiver-view resolution shared by borrow checking and diagnostics.
// Same-package callers see package-inferred receiver views (falling back to explicit
// `exported_receiver_view` when inactive); cross-package callers strictly see
// `exported_receiver_view`.
ResolvedCallReceiverView resolve_call_receiver_view(const Program& program,
                                                           const ReceiverViewLookup* receiver_views,
                                                           size_t current_unit, const Expr& call) {
    ResolvedCallReceiverView out;
    if (!receiver_views || call.dyn_slot != -1 || call.args.empty() || !call.args[0]) {
        return out;
    }
    const auto [callee_unit, callee] = receiver_views->callee(call);
    out.callee = callee;
    out.callee_unit = callee_unit;
    if (!callee || callee_unit == SIZE_MAX || callee_unit >= program.units.size() ||
        current_unit >= program.units.size()) {
        return out;
    }
    out.same_package = same_package_units(program, callee_unit, current_unit);
    if (!call.args[0]->type.reference() || !call.args[0]->type.element ||
        call.args[0]->type.element->contains_borrow() ||
        call.args[0]->type.element->contains_result()) {
        return out;
    }
    const ReceiverView* candidate = nullptr;
    if (callee->exported_receiver_view.active) {
        candidate = &callee->exported_receiver_view;
    } else if (out.same_package && callee->inferred_receiver_view.active) {
        candidate = &callee->inferred_receiver_view;
    }
    if (candidate &&
        !(call.borrow_source == 0 && call.type.contains_borrow() && candidate->entries.empty())) {
        out.view = candidate;
    }
    return out;
}

void infer_receiver_views(Program& program, const ReceiverViewLookup& lookup,
                          const std::vector<size_t>& order, size_t workers) {
    struct UnitMethod {
        size_t unit_idx;
        Function* fn;
        const Structure* st;
        RvSelfInfo info;
    };
    std::vector<std::vector<UnitMethod>> per_unit(order.size());
    const auto scan_unit = [&](size_t oi) {
        const size_t unit_idx = order[oi];
        auto& unit = *program.units[unit_idx];
        auto& out = per_unit[oi];
        auto register_fn = [&](Function& f) {
            if (f.summary_skipped) {
                return;
            }
            f.inferred_receiver_view = {};
            const Structure* st = nullptr;
            if (!rv_eligible_method(program, f, st)) {
                return;
            }
            const int self_sym = f.parameters[0].symbol;
            if (self_sym < 0) {
                return;
            }
            RvMethodWalk walker{program, lookup, st, unit_idx, self_sym, {}, {}, {}};
            walker.walk_stmt(*f.body);
            out.push_back({unit_idx, &f, st, std::move(walker.info)});
        };
        for (auto& f : unit.module.functions) {
            register_fn(f);
        }
        for (auto& fp : unit.module.synthesized_methods) {
            if (fp) {
                register_fn(*fp);
            }
        }
    };
    if (workers > 1 && order.size() >= 4 && !thread_scopes_bound()) {
        const auto errors = run_frontend_pool(workers, order.size(), [&](size_t oi) {
            scan_unit(oi);
            return true;
        });
        for (const auto& err : errors) {
            if (err) {
                std::rethrow_exception(err);
            }
        }
    } else {
        for (size_t oi = 0; oi < order.size(); ++oi) {
            scan_unit(oi);
        }
    }
    size_t total_methods = 0;
    for (const auto& v : per_unit) {
        total_methods += v.size();
    }
    if (total_methods == 0) {
        return;
    }
    std::unordered_map<Function*, RvSelfInfo> info_map;
    info_map.reserve(total_methods);
    std::vector<std::tuple<size_t, Function*, const Structure*>> methods;
    methods.reserve(total_methods);
    for (auto& v : per_unit) {
        for (auto& m : v) {
            info_map.emplace(m.fn, std::move(m.info));
            methods.emplace_back(m.unit_idx, m.fn, m.st);
        }
    }
    // Monotone worklist fixpoint across same-unit call edges.
    bool changed = true;
    while (changed) {
        changed = false;
        for (const auto& [unit_idx, f, st] : methods) {
            (void)unit_idx;
            (void)st;
            auto& caller_info = info_map.at(f);
            if (caller_info.whole) {
                continue;
            }
            for (const auto& [callee, call_span] : caller_info.edges) {
                auto callee_it = info_map.find(const_cast<Function*>(callee));
                if (callee_it != info_map.end()) {
                    if (callee_it->second.whole) {
                        caller_info.whole = true;
                        caller_info.whole_span = call_span;
                        changed = true;
                        break;
                    }
                    for (auto ce : callee_it->second.entries) {
                        ce.span = call_span;
                        if (rv_merge_entry(caller_info.entries, ce)) {
                            changed = true;
                        }
                    }
                } else if (callee->inferred_receiver_view.active) {
                    for (auto ce : callee->inferred_receiver_view.entries) {
                        ce.span = call_span;
                        if (rv_merge_entry(caller_info.entries, ce)) {
                            changed = true;
                        }
                    }
                } else {
                    caller_info.whole = true;
                    caller_info.whole_span = call_span;
                    changed = true;
                    break;
                }
            }
        }
    }
    for (const auto& [unit_idx, f, st] : methods) {
        auto& info = info_map.at(f);
        if (!info.whole) {
            f->inferred_receiver_view.active = true;
            f->inferred_receiver_view.entries = info.entries;
        } else {
            f->inferred_receiver_view = {};
        }
        if (f->receiver_view_written && f->exported_receiver_view.active) {
            auto& source = *program.units[unit_idx]->source;
            recover(source, [&] {
                if (info.whole) {
                    source.fail("E0201",
                                "method body uses whole `self`, which exceeds its written "
                                "receiver view",
                                info.whole_span);
                }
                for (const auto& used : info.entries) {
                    if (!rv_covered_by(f->exported_receiver_view, used)) {
                        const std::string field = rv_format_entry_names(program, st, used);
                        source.fail("E0201",
                                    std::string(used.exclusive ? "method mutably borrows `self."
                                                               : "method borrows `self.") +
                                        field + "`, which is not permitted by its receiver view",
                                    used.span);
                    }
                }
            });
        }
    }
}

ReceiverViewLookup::ReceiverViewLookup(const Program& program) {
    size_t total_fns = 0;
    for (const auto& u : program.units) {
        total_fns += u->module.functions.size() + u->module.synthesized_methods.size();
    }
    unit_of.reserve(total_fns);
    by_link.reserve(total_fns);
    for (size_t u = 0; u < program.units.size(); ++u) {
        const auto& unit = *program.units[u];
        const auto contains_role = [&](LangItem role) {
            return std::ranges::any_of(unit.module.structures, [&](const Structure& decl) {
                return program.lang_struct(role) == &decl;
            });
        };
        const bool local_tasks = unit.shipped_std && program.lang_struct(LangItem::Task) &&
                                 contains_role(LangItem::Task) &&
                                 contains_role(LangItem::LocalExecutor);
        for (const auto& f : program.units[u]->module.functions) {
            // The trusted contract covers only these declarations in the
            // defining unit of both sealed types. Callers use identity.
            if (local_tasks && f.public_symbol && !f.poisoned) {
                if (f.name == "Task.new" && f.parameters.size() == 1) {
                    task_new = &f;
                } else if (f.name == "Task.take" && f.parameters.size() == 1) {
                    task_take = &f;
                } else if (f.name == "LocalExecutor.spawn_in" && f.parameters.size() == 2) {
                    task_spawn = &f;
                } else if (f.name == "LocalExecutor.run" && f.parameters.size() == 1) {
                    task_run = &f;
                }
            }
            unit_of.emplace(&f, u);
            if (!f.link_name.empty()) {
                by_link.emplace(f.link_name, std::pair{u, &f});
            }
        }
        for (const auto& fp : program.units[u]->module.synthesized_methods) {
            if (fp) {
                unit_of.emplace(fp.get(), u);
                if (!fp->link_name.empty()) {
                    by_link.emplace(fp->link_name, std::pair{u, fp.get()});
                }
            }
        }
    }
}

} // namespace crux::borrow_internal
