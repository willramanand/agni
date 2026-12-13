#include "pinning.hpp"

#include "borrow_cfg.hpp"
#include "diagnostic_rules.hpp"

#include <algorithm>
#include <unordered_map>
#include <unordered_set>

namespace crux::pinning {
namespace {

bool has_task_fixed_ann(const std::vector<BuiltinAnnotation>& annotations) {
    for (const auto& a : annotations) {
        if (a.space == "task" && a.name == "fixed") {
            return true;
        }
    }
    return false;
}

bool is_fixed_step(const Program& program, const std::unordered_set<const Structure*>& fixed_structs,
                   const std::unordered_set<const Enumeration*>& fixed_enums, const Type& t,
                   size_t depth = 0) {
    if (depth > 128) {
        return false;
    }
    switch (t.form) {
    case Type::Named: {
        if (program.structures) {
            if (const auto it = program.structures->find(t.name.str());
                it != program.structures->end() && it->second) {
                return fixed_structs.contains(it->second);
            }
        }
        if (program.enumerations) {
            if (const auto it = program.enumerations->find(t.name.str());
                it != program.enumerations->end() && it->second) {
                return fixed_enums.contains(it->second);
            }
        }
        return false;
    }
    case Type::Optional:
        return t.element && is_fixed_step(program, fixed_structs, fixed_enums, *t.element, depth + 1);
    case Type::Array:
        if (t.length == Type::unsized || !t.element) {
            return false;
        }
        return is_fixed_step(program, fixed_structs, fixed_enums, *t.element, depth + 1);
    case Type::Result:
        return (t.element &&
                is_fixed_step(program, fixed_structs, fixed_enums, *t.element, depth + 1)) ||
               (t.error && is_fixed_step(program, fixed_structs, fixed_enums, *t.error, depth + 1));
    case Type::Tuple:
        if (!t.params) {
            return false;
        }
        return std::ranges::any_of(*t.params, [&](const Type& elem) {
            return is_fixed_step(program, fixed_structs, fixed_enums, elem, depth + 1);
        });
    // Cut points: indirection, views, raw pointers, opaque generic params, function pointers.
    case Type::Owner:
    case Type::SharedReference:
    case Type::MutableReference:
    case Type::Pointer:
    case Type::ConstPointer:
    case Type::Interface:
    case Type::FnPointer:
    case Type::Parameter:
        return false;
    }
    return false;
}

const GenericParam* find_generic_param(const Program& program, const Function* fn,
                                       std::string_view name) {
    if (!fn) {
        return nullptr;
    }
    for (const auto& g : fn->generics) {
        if (g.name == name) {
            return &g;
        }
    }
    const auto dot = fn->name.find('.');
    if (dot != std::string::npos) {
        if (fn->receiver && !fn->parameters.empty()) {
            const Type* recv = fn->parameters[0].type.element
                                   ? fn->parameters[0].type.element.get()
                                   : &fn->parameters[0].type;
            if (recv && recv->form == Type::Named) {
                const std::string key = recv->name.str();
                if (program.structures) {
                    if (const auto it = program.structures->find(key);
                        it != program.structures->end() && it->second) {
                        for (const auto& g : it->second->generics) {
                            if (g.name == name) {
                                return &g;
                            }
                        }
                    }
                }
                if (program.enumerations) {
                    if (const auto it = program.enumerations->find(key);
                        it != program.enumerations->end() && it->second) {
                        for (const auto& g : it->second->generics) {
                            if (g.name == name) {
                                return &g;
                            }
                        }
                    }
                }
            }
        }
        const std::string short_owner = fn->name.substr(0, dot);
        for (const auto& u : program.units) {
            if (!u) {
                continue;
            }
            const bool owns_fn = std::ranges::any_of(
                u->module.functions, [&](const Function& cand) { return &cand == fn; });
            if (!owns_fn) {
                continue;
            }
            for (const auto& st : u->module.structures) {
                if (st.name == short_owner) {
                    for (const auto& g : st.generics) {
                        if (g.name == name) {
                            return &g;
                        }
                    }
                }
            }
            for (const auto& en : u->module.enumerations) {
                if (en.name == short_owner) {
                    for (const auto& g : en.generics) {
                        if (g.name == name) {
                            return &g;
                        }
                    }
                }
            }
        }
    }
    return nullptr;
}

bool contains_maybe_fixed_param(const Program& program, const FixedIndex& index, const Type& t,
                                const Function* current_fn,
                                const std::vector<GenericParam>* decl_generics,
                                const std::unordered_map<std::string, Type>* subst,
                                std::unordered_set<const void*>& visiting, size_t depth) {
    if (depth > 128) {
        return false;
    }
    switch (t.form) {
    case Type::Parameter: {
        const std::string pname = t.name.str();
        if (pname.ends_with(".Output")) {
            // Associated Operation.Output values are returned/moved out of Poll::ready by value
            // (e.g. Join/Join3/Select out_a replacement) and never pinned inside the combinator.
            return false;
        }
        if (subst) {
            if (const auto sit = subst->find(pname); sit != subst->end()) {
                return is_fixed_type(program, index, sit->second) ||
                       contains_maybe_fixed_param(program, index, sit->second, current_fn, nullptr,
                                                  nullptr, visiting, depth + 1);
            }
        }
        const GenericParam* param = nullptr;
        if (decl_generics) {
            for (const auto& g : *decl_generics) {
                if (g.name == pname) {
                    param = &g;
                    break;
                }
            }
        }
        if (!param && !decl_generics) {
            param = find_generic_param(program, current_fn, pname);
        }
        if (param && (param->copy_bound || param->plain_bound)) {
            return false; // P5: Copy/Plain bound rules out any Fixed instantiation
        }
        return true;
    }
    case Type::Named: {
        if (program.structures) {
            if (const auto it = program.structures->find(t.name.str());
                it != program.structures->end() && it->second) {
                const Structure* st = it->second;
                if (st->c_opaque || !visiting.insert(st).second) {
                    return false;
                }
                std::unordered_map<std::string, Type> child_subst;
                const std::unordered_map<std::string, Type>* next_subst = nullptr;
                const std::vector<GenericParam>* next_decl_generics = nullptr;
                if (t.args && !t.args->empty() && !st->generics.empty() &&
                    t.args->size() == st->generics.size()) {
                    for (size_t i = 0; i < st->generics.size(); ++i) {
                        child_subst.emplace(st->generics[i].name, (*t.args)[i].type);
                    }
                    next_subst = &child_subst;
                    next_decl_generics = &st->generics;
                } else if (!st->instance_of && !st->generics.empty()) {
                    next_decl_generics = &st->generics;
                }
                const bool hit = std::ranges::any_of(st->fields, [&](const Field& f) {
                    return contains_maybe_fixed_param(program, index, f.type, current_fn,
                                                      next_decl_generics, next_subst, visiting,
                                                      depth + 1);
                });
                visiting.erase(st);
                return hit;
            }
        }
        if (program.enumerations) {
            if (const auto it = program.enumerations->find(t.name.str());
                it != program.enumerations->end() && it->second) {
                const Enumeration* en = it->second;
                if (!visiting.insert(en).second) {
                    return false;
                }
                std::unordered_map<std::string, Type> child_subst;
                const std::unordered_map<std::string, Type>* next_subst = nullptr;
                const std::vector<GenericParam>* next_decl_generics = nullptr;
                if (t.args && !t.args->empty() && !en->generics.empty() &&
                    t.args->size() == en->generics.size()) {
                    for (size_t i = 0; i < en->generics.size(); ++i) {
                        child_subst.emplace(en->generics[i].name, (*t.args)[i].type);
                    }
                    next_subst = &child_subst;
                    next_decl_generics = &en->generics;
                } else if (!en->instance_of && !en->generics.empty()) {
                    next_decl_generics = &en->generics;
                }
                bool hit = false;
                for (const auto& v : en->variants) {
                    if (v.inactive) {
                        continue;
                    }
                    if (std::ranges::any_of(v.fields, [&](const Field& f) {
                            return contains_maybe_fixed_param(program, index, f.type, current_fn,
                                                              next_decl_generics, next_subst,
                                                              visiting, depth + 1);
                        })) {
                        hit = true;
                        break;
                    }
                }
                visiting.erase(en);
                return hit;
            }
        }
        return false;
    }
    case Type::Optional:
        return t.element && contains_maybe_fixed_param(program, index, *t.element, current_fn,
                                                       decl_generics, subst, visiting, depth + 1);
    case Type::Array:
        if (t.length == Type::unsized || !t.element) {
            return false;
        }
        return contains_maybe_fixed_param(program, index, *t.element, current_fn, decl_generics,
                                          subst, visiting, depth + 1);
    case Type::Result:
        return (t.element && contains_maybe_fixed_param(program, index, *t.element, current_fn,
                                                        decl_generics, subst, visiting,
                                                        depth + 1)) ||
               (t.error && contains_maybe_fixed_param(program, index, *t.error, current_fn,
                                                      decl_generics, subst, visiting, depth + 1));
    case Type::Tuple:
        if (!t.params) {
            return false;
        }
        return std::ranges::any_of(*t.params, [&](const Type& elem) {
            return contains_maybe_fixed_param(program, index, elem, current_fn, decl_generics,
                                              subst, visiting, depth + 1);
        });
    case Type::Owner:
    case Type::SharedReference:
    case Type::MutableReference:
    case Type::Pointer:
    case Type::ConstPointer:
    case Type::Interface:
    case Type::FnPointer:
        return false;
    }
    return false;
}

bool is_pin_kind_unsafe_for_move(PinKind kind) {
    return kind != PinKind::NonFixed;
}

struct PlaceStep {
    enum class Kind : uint8_t { Field, DerefOwn, DerefPinRef, ArrayElem };
    Kind kind;
    std::string name;

    bool operator==(const PlaceStep& other) const = default;
};

struct TrackedPlace {
    int symbol = -1;
    std::vector<PlaceStep> steps;
    Span pinned_at{};
};

bool places_overlap(const TrackedPlace& a, const TrackedPlace& b) {
    if (a.symbol < 0 || a.symbol != b.symbol) {
        return false;
    }
    const size_t n = std::min(a.steps.size(), b.steps.size());
    for (size_t i = 0; i < n; ++i) {
        if (a.steps[i] != b.steps[i]) {
            return false;
        }
    }
    // An `own` heap dereference (`*b`) does not relocate when its owning stack handle (`b`) moves.
    for (size_t i = n; i < a.steps.size(); ++i) {
        if (a.steps[i].kind == PlaceStep::Kind::DerefOwn) {
            return false;
        }
    }
    for (size_t i = n; i < b.steps.size(); ++i) {
        if (b.steps[i].kind == PlaceStep::Kind::DerefOwn) {
            return false;
        }
    }
    return true;
}

bool place_within_or_equal(const TrackedPlace& parent, const TrackedPlace& candidate) {
    if (parent.symbol < 0 || parent.symbol != candidate.symbol ||
        candidate.steps.size() < parent.steps.size()) {
        return false;
    }
    for (size_t i = 0; i < parent.steps.size(); ++i) {
        if (parent.steps[i] != candidate.steps[i]) {
            return false;
        }
    }
    return true;
}

struct PinRefInfo {
    Span pinned_at{};
};

struct FlowState {
    std::vector<TrackedPlace> pinned_places;
    std::unordered_map<int, PinRefInfo> pin_refs;
    std::unordered_map<int, TrackedPlace> ref_origins;

    bool operator==(const FlowState& other) const {
        if (pinned_places.size() != other.pinned_places.size() ||
            pin_refs.size() != other.pin_refs.size() ||
            ref_origins.size() != other.ref_origins.size()) {
            return false;
        }
        for (const auto& [sym, info] : pin_refs) {
            if (!other.pin_refs.contains(sym)) {
                return false;
            }
            (void)info;
        }
        for (const auto& [sym, orig] : ref_origins) {
            const auto it = other.ref_origins.find(sym);
            if (it == other.ref_origins.end() || it->second.symbol != orig.symbol ||
                it->second.steps != orig.steps) {
                return false;
            }
        }
        for (size_t i = 0; i < pinned_places.size(); ++i) {
            if (pinned_places[i].symbol != other.pinned_places[i].symbol ||
                pinned_places[i].steps != other.pinned_places[i].steps) {
                return false;
            }
        }
        return true;
    }

    void add_pinned(TrackedPlace p) {
        for (const auto& existing : pinned_places) {
            if (existing.symbol == p.symbol && existing.steps == p.steps) {
                return;
            }
        }
        pinned_places.push_back(std::move(p));
    }

    void join_from(const FlowState& incoming) {
        for (const auto& p : incoming.pinned_places) {
            add_pinned(p);
        }
        for (const auto& [sym, info] : incoming.pin_refs) {
            pin_refs.try_emplace(sym, info);
        }
        for (const auto& [sym, orig] : incoming.ref_origins) {
            ref_origins.try_emplace(sym, orig);
        }
    }

    const TrackedPlace* find_overlap(const TrackedPlace& p) const {
        for (const auto& existing : pinned_places) {
            if (places_overlap(existing, p)) {
                return &existing;
            }
        }
        return nullptr;
    }

    void clear_place(const TrackedPlace& overwritten) {
        if (std::ranges::any_of(overwritten.steps, [](const PlaceStep& s) {
                return s.kind == PlaceStep::Kind::ArrayElem;
            })) {
            // Writing to arr[i] leaves sibling elements arr[j] pinned.
            return;
        }
        std::erase_if(pinned_places, [&](const TrackedPlace& existing) {
            return place_within_or_equal(overwritten, existing);
        });
    }

    void erase_symbol(int sym) {
        if (sym < 0) {
            return;
        }
        std::erase_if(pinned_places, [&](const TrackedPlace& p) { return p.symbol == sym; });
        pin_refs.erase(sym);
        ref_origins.erase(sym);
    }
};

struct FnLookup {
    std::unordered_map<std::string_view, const Function*> by_link;
    std::unordered_map<std::string_view, const Function*> by_name;
    const Interface* op_iface = nullptr;
    std::unordered_set<const Function*> op_poll_fns;
    std::unordered_set<std::string> copy_or_plain_nominals;
};

FnLookup build_fn_lookup(const Program& program) {
    FnLookup out;
    out.op_iface = program.lang_interface(LangItem::Operation);
    if (out.op_iface) {
        for (const auto& [key, val] : program.conformance_methods) {
            if (std::get<0>(key) == out.op_iface && std::get<3>(key) == "poll" && val.first) {
                out.op_poll_fns.insert(val.first);
            }
        }
    }
    for (const auto& u : program.units) {
        if (!u) {
            continue;
        }
        for (const auto& f : u->module.functions) {
            if (!f.link_name.empty()) {
                out.by_link.try_emplace(f.link_name, &f);
            }
            if (!f.name.empty()) {
                out.by_name.try_emplace(f.name, &f);
            }
        }
        for (const auto& fp : u->module.synthesized_methods) {
            if (!fp) {
                continue;
            }
            if (!fp->link_name.empty()) {
                out.by_link.try_emplace(fp->link_name, fp.get());
            }
        }
    }
    for (const auto& [iface, target] : program.conformances) {
        if (iface && (iface->name == "Copy" || iface->name == "Plain")) {
            out.copy_or_plain_nominals.insert(target);
        }
    }
    return out;
}

bool is_operation_poll_fn(const Program& program, const FnLookup& lookup, const Function* f) {
    if (!f || !f->receiver || f->parameters.empty() ||
        f->parameters[0].type.form != Type::MutableReference) {
        return false;
    }
    if (f->conformance_qualifier && lookup.op_iface && f->conformance_qualifier->name == "Operation") {
        return f->name.ends_with(".poll");
    }
    if (lookup.op_poll_fns.contains(f)) {
        return true;
    }
    if (!lookup.op_iface) {
        return false;
    }
    const bool name_is_poll =
        f->name == "poll" || f->name.ends_with(".poll") || f->name.ends_with(".Operation.poll");
    if (!name_is_poll) {
        return false;
    }
    const Type* recv_elem = f->parameters[0].type.element.get();
    if (!recv_elem) {
        return false;
    }
    const std::string rname = recv_elem->name.str();
    if (program.conformances.contains({lookup.op_iface, rname}) ||
        program.conformance_conditions.contains({lookup.op_iface, rname})) {
        return true;
    }
    const auto lt = rname.find('<');
    if (lt != std::string::npos) {
        const std::string base = rname.substr(0, lt);
        return program.conformances.contains({lookup.op_iface, base}) ||
               program.conformance_conditions.contains({lookup.op_iface, base});
    }
    return false;
}

bool is_pin_parameter(const Program& program, const FnLookup& lookup, const PinParamOverride* overrides,
                      const Function* callee, size_t idx, const Expr* call_expr = nullptr) {
    if (overrides && callee) {
        if (!callee->link_name.empty()) {
            if (const auto it = overrides->pin_params.find(callee->link_name);
                it != overrides->pin_params.end() &&
                std::ranges::find(it->second, idx) != it->second.end()) {
                return true;
            }
        }
        if (const auto it = overrides->pin_params.find(callee->name);
            it != overrides->pin_params.end() &&
            std::ranges::find(it->second, idx) != it->second.end()) {
            return true;
        }
    }
    if (idx == 0 && call_expr) {
        if (lookup.op_iface &&
            (call_expr->bound_interface == lookup.op_iface ||
             call_expr->dyn_interface == lookup.op_iface) &&
            call_expr->text == "poll") {
            return true;
        }
    }
    if (idx == 0 && is_operation_poll_fn(program, lookup, callee)) {
        return true;
    }
    return false;
}

class FunctionPinChecker {
  public:
    FunctionPinChecker(const Program& program, const FixedIndex& fixed, const FnLookup& lookup,
                       const PinParamOverride* overrides, Source& source, const Function& fn)
        : program(program), fixed(fixed), lookup(lookup), overrides(overrides), source(source),
          fn(fn) {
        for (const auto& p : fn.parameters) {
            if (p.symbol >= 0) {
                symbol_types[p.symbol] = p.type;
                symbol_names[p.symbol] = p.name;
            }
        }
        for (size_t i = 0; i < fn.parameters.size(); ++i) {
            if (fn.parameters[i].symbol >= 0 &&
                is_pin_parameter(program, lookup, overrides, &fn, i) &&
                fn.parameters[i].type.form == Type::MutableReference &&
                fn.parameters[i].type.element &&
                is_pin_kind_unsafe_for_move(
                    classify_type(program, fixed, *fn.parameters[i].type.element, &fn))) {
                entry_pin_refs.emplace(fn.parameters[i].symbol, PinRefInfo{fn.parameters[i].span});
            }
        }
    }

    void run() {
        if (!fn.body) {
            return;
        }
        borrow_cfg::Forward cfg = borrow_cfg::build_forward(*fn.body);
        const auto ranks = borrow_cfg::forward_rank(cfg);
        std::vector<uint32_t> order;
        order.reserve(cfg.blocks.size());
        for (uint32_t b = 0; b < cfg.blocks.size(); ++b) {
            if (ranks[b] != UINT32_MAX) {
                order.push_back(b);
            }
        }
        std::sort(order.begin(), order.end(),
                  [&](uint32_t a, uint32_t b) { return ranks[a] < ranks[b]; });

        std::vector<FlowState> block_in(cfg.blocks.size());
        std::vector<FlowState> block_out(cfg.blocks.size());
        std::vector<uint8_t> has_out(cfg.blocks.size(), 0);
        if (!cfg.blocks.empty()) {
            block_in[0].pin_refs = entry_pin_refs;
        }

        // Per-block outgoing match/if-let binding state propagated along outgoing edges.
        std::vector<bool> blk_match_pin(cfg.blocks.size(), false);
        std::vector<std::optional<TrackedPlace>> blk_match_place(cfg.blocks.size());

        // Fixed-point forward CFG pass (check only on final pass once state stabilizes).
        bool changed = true;
        size_t iter = 0;
        const size_t max_iters = cfg.blocks.size() * 4 + 8;
        while (changed && iter < max_iters) {
            changed = false;
            ++iter;
            for (const uint32_t b : order) {
                FlowState in_state;
                if (b == 0) {
                    in_state.pin_refs = entry_pin_refs;
                } else {
                    for (const auto& edge : cfg.block_predecessors(b)) {
                        if (edge.from >= block_out.size() || !has_out[edge.from]) {
                            continue;
                        }
                        FlowState edge_state = block_out[edge.from];
                        const auto& pred = cfg.blocks[edge.from];
                        if (pred.branch == borrow_cfg::ForwardBlock::If && pred.stmt &&
                            pred.stmt->kind == Stmt::IfLet && edge.index == 0) {
                            apply_if_let_binding(*pred.stmt, blk_match_pin[edge.from],
                                                 blk_match_place[edge.from]
                                                     ? &*blk_match_place[edge.from]
                                                     : nullptr,
                                                 edge_state);
                        } else if (pred.branch == borrow_cfg::ForwardBlock::Match && pred.stmt &&
                                   pred.stmt->expr &&
                                   edge.index < pred.stmt->expr->arms.size() &&
                                   pred.stmt->expr->arms[edge.index]) {
                            bind_arm_patterns(*pred.stmt->expr->arms[edge.index],
                                              blk_match_pin[edge.from],
                                              blk_match_place[edge.from]
                                                  ? &*blk_match_place[edge.from]
                                                  : nullptr,
                                              edge_state);
                        }
                        in_state.join_from(edge_state);
                    }
                }
                FlowState cur = in_state;
                last_match_scrutinee_pin = false;
                last_match_scrutinee_place.reset();
                run_block(cfg, cfg.blocks[b], cur, false);
                if (!has_out[b] || !(cur == block_out[b]) || !(in_state == block_in[b]) ||
                    blk_match_pin[b] != last_match_scrutinee_pin ||
                    blk_match_place[b].has_value() != last_match_scrutinee_place.has_value() ||
                    (blk_match_place[b] &&
                     (blk_match_place[b]->symbol != last_match_scrutinee_place->symbol ||
                      blk_match_place[b]->steps != last_match_scrutinee_place->steps))) {
                    block_in[b] = std::move(in_state);
                    block_out[b] = std::move(cur);
                    blk_match_pin[b] = last_match_scrutinee_pin;
                    blk_match_place[b] = last_match_scrutinee_place;
                    has_out[b] = 1;
                    changed = true;
                }
            }
        }

        // Final deterministic pass emitting diagnostics along reachable blocks in rank order.
        for (const uint32_t b : order) {
            FlowState cur = block_in[b];
            run_block(cfg, cfg.blocks[b], cur, true);
        }
    }

  private:
    const Program& program;
    const FixedIndex& fixed;
    const FnLookup& lookup;
    const PinParamOverride* overrides;
    Source& source;
    const Function& fn;

    std::unordered_map<int, Type> symbol_types;
    std::unordered_map<int, std::string> symbol_names;
    std::unordered_map<int, PinRefInfo> entry_pin_refs;
    bool in_unsafe_block = false;
    std::unordered_set<uint64_t> emitted_keys;

    void emit(const diagnostic_rules::Rule& rule, Span span, std::string msg, std::string op,
              std::string note, std::string place, Span origin_span = {},
              std::string origin_msg = {}) {
        const uint64_t key =
            (static_cast<uint64_t>(span.start) << 32) ^ static_cast<uint64_t>(span.end) ^
            std::hash<std::string_view>{}(rule.name);
        if (!emitted_keys.insert(key).second) {
            return;
        }
        auto d = diagnostic_rules::error(source, rule, span, std::move(msg), std::move(op),
                                         std::move(note));
        if (d.facts) {
            d.facts->place = std::move(place);
            if (origin_span.start < origin_span.end && origin_span.end <= source.text.size()) {
                d.facts->origin.push_back(
                    {"pin", source.locate(origin_span), std::move(origin_msg)});
            }
        }
        source.diagnostics.push_back(std::move(d));
    }

    const Function* resolve_callee(const Expr& e) const {
        if (e.instance_call && e.instance_call->generic) {
            return e.instance_call->generic;
        }
        if (!e.link_name.empty()) {
            if (const auto it = lookup.by_link.find(e.link_name); it != lookup.by_link.end()) {
                return it->second;
            }
        }
        if (!e.text.empty()) {
            if (const auto it = lookup.by_name.find(e.text); it != lookup.by_name.end()) {
                return it->second;
            }
        }
        return nullptr;
    }

    // Attempts to build a tracked place chain for `e` under P1.
    // Returns false if `e` passes through an untracked indirection (index_mut call, cell, plain
    // `&mut`, raw pointer outside `unsafe`).
    bool extract_tracked_place(const Expr& e, const FlowState& state, TrackedPlace& out,
                               bool allow_unpinned_raw_in_unsafe,
                               bool allow_ref_origin = false) const {
        switch (e.kind) {
        case Expr::Name:
            if (e.symbol >= 0 && e.link_name.empty()) {
                out.symbol = e.symbol;
                out.steps.clear();
                out.pinned_at = e.span;
                return true;
            }
            return false;
        case Expr::Member:
            if (!e.args.empty() && e.args[0]) {
                if (!extract_tracked_place(*e.args[0], state, out, allow_unpinned_raw_in_unsafe,
                                           allow_ref_origin)) {
                    return false;
                }
                out.steps.push_back({PlaceStep::Kind::Field, e.text});
                out.pinned_at = e.span;
                return true;
            }
            return false;
        case Expr::Index:
            // Only fixed-size array indexing (`Type::Array`, non-slice) is structurally tracked.
            if (!e.args.empty() && e.args[0] && e.args[0]->type.form == Type::Array &&
                e.args[0]->type.length != Type::unsized) {
                if (!extract_tracked_place(*e.args[0], state, out, allow_unpinned_raw_in_unsafe,
                                           allow_ref_origin)) {
                    return false;
                }
                out.steps.push_back({PlaceStep::Kind::ArrayElem, ""});
                out.pinned_at = e.span;
                return true;
            }
            return false;
        case Expr::Dereference:
            if (!e.args.empty() && e.args[0]) {
                const Expr& ptr = *e.args[0];
                if (ptr.type.form == Type::Owner) {
                    if (!extract_tracked_place(ptr, state, out, allow_unpinned_raw_in_unsafe,
                                               allow_ref_origin)) {
                        return false;
                    }
                    out.steps.push_back({PlaceStep::Kind::DerefOwn, ""});
                    out.pinned_at = e.span;
                    return true;
                }
                if (ptr.type.form == Type::MutableReference && ptr.kind == Expr::Name &&
                    ptr.symbol >= 0 &&
                    (state.pin_refs.contains(ptr.symbol) ||
                     (allow_ref_origin && state.ref_origins.contains(ptr.symbol)))) {
                    out.symbol = ptr.symbol;
                    out.steps = {{PlaceStep::Kind::DerefPinRef, ""}};
                    out.pinned_at = e.span;
                    return true;
                }
                if (allow_unpinned_raw_in_unsafe && in_unsafe_block &&
                    (ptr.type.form == Type::Pointer || ptr.type.form == Type::ConstPointer)) {
                    if (extract_tracked_place(ptr, state, out, allow_unpinned_raw_in_unsafe,
                                               allow_ref_origin)) {
                        out.steps.push_back({PlaceStep::Kind::DerefPinRef, "raw"});
                        out.pinned_at = e.span;
                        return true;
                    }
                }
            }
            return false;
        case Expr::Cast:
            if (!e.args.empty() && e.args[0] && e.args[0]->is_place) {
                return extract_tracked_place(*e.args[0], state, out, allow_unpinned_raw_in_unsafe,
                                             allow_ref_origin);
            }
            return false;
        default:
            return false;
        }
    }

    struct ExprValue {
        bool is_pin_ref = false;
        std::optional<TrackedPlace> ref_origin;
    };

    // Records `place` as pinned, also propagating through `ref_origins` if rooted at `DerefPinRef`.
    void record_pinning_place(TrackedPlace place, Span pinned_at, FlowState& state) const {
        place.pinned_at = pinned_at;
        if (!place.steps.empty() && place.steps[0].kind == PlaceStep::Kind::DerefPinRef) {
            if (const auto it = state.ref_origins.find(place.symbol);
                it != state.ref_origins.end()) {
                TrackedPlace resolved = it->second;
                resolved.steps.insert(resolved.steps.end(), place.steps.begin() + 1,
                                      place.steps.end());
                resolved.pinned_at = pinned_at;
                state.add_pinned(std::move(resolved));
            }
            if (place.symbol >= 0) {
                state.pin_refs.try_emplace(place.symbol, PinRefInfo{pinned_at});
            }
        }
        state.add_pinned(std::move(place));
    }

    // Checks whether `p` extracted from `target` conflicts with an active pin or `DerefPinRef`.
    void check_tracked_place_move(const Expr& target, const TrackedPlace& p, Span diag_span,
                                  const FlowState& state, bool emit_diags) {
        if (!p.steps.empty() && p.steps[0].kind == PlaceStep::Kind::DerefPinRef &&
            is_pin_kind_unsafe_for_move(classify_type(program, fixed, target.type, &fn))) {
            if (emit_diags) {
                const auto ref_it = state.pin_refs.find(p.symbol);
                const Span orig_span = ref_it != state.pin_refs.end() ? ref_it->second.pinned_at : Span{};
                emit(diagnostic_rules::pin_move, diag_span,
                     "cannot move pinned value through reference", "pin.move",
                     "Values behind a pinned '&mut' cannot be moved or swapped out.",
                     target.text, orig_span, orig_span.end > orig_span.start ? "pinned here" : "");
            }
            return;
        }
        const TrackedPlace* pinned = state.find_overlap(p);
        if (!pinned && p.symbol >= 0 && !p.steps.empty() &&
            p.steps[0].kind == PlaceStep::Kind::DerefPinRef) {
            if (const auto it = state.ref_origins.find(p.symbol);
                it != state.ref_origins.end()) {
                TrackedPlace resolved = it->second;
                resolved.steps.insert(resolved.steps.end(), p.steps.begin() + 1, p.steps.end());
                pinned = state.find_overlap(resolved);
            }
        }
        if (pinned && emit_diags) {
            const auto name_it = symbol_names.find(p.symbol);
            const std::string label =
                name_it != symbol_names.end() ? name_it->second : target.text;
            emit(diagnostic_rules::pin_move, diag_span,
                 "cannot move '" + label + "' after it has been pinned", "pin.move",
                 "A pinned value must remain at its address until overwritten or "
                 "dropped in place.",
                 label, pinned->pinned_at, "pinned here");
        }
    }

    // Detects dereference rooted directly inside an `own T` handle (`*b`, `(*b).field`, ...).
    bool rooted_inside_own(const Expr& e) const {
        const Expr* cur = &e;
        while (cur) {
            if (cur->kind == Expr::Dereference && !cur->args.empty() && cur->args[0]) {
                if (cur->args[0]->type.form == Type::Owner) {
                    return true;
                }
                cur = cur->args[0].get();
                continue;
            }
            if ((cur->kind == Expr::Member || cur->kind == Expr::Index) && !cur->args.empty()) {
                cur = cur->args[0].get();
                continue;
            }
            break;
        }
        return false;
    }

    bool eval_expr(const Expr& e, FlowState& state, bool emit_diags) {
        return eval_expr_ext(e, state, emit_diags).is_pin_ref;
    }

    // Evaluates `e` in forward order and returns pin-ref status and tracked place origin.
    ExprValue eval_expr_ext(const Expr& e, FlowState& state, bool emit_diags) {
        switch (e.kind) {
        case Expr::Borrow: {
            if (e.args.empty() || !e.args[0]) {
                return {};
            }
            const bool is_mut = e.type.form == Type::MutableReference;
            const Expr& target = *e.args[0];
            if (!is_mut) {
                eval_expr_ext(target, state, emit_diags);
                return {};
            }
            TrackedPlace p;
            bool is_pin = false;
            std::optional<TrackedPlace> origin;
            if (extract_tracked_place(target, state, p, true)) {
                if (!p.steps.empty() && p.steps[0].kind == PlaceStep::Kind::DerefPinRef) {
                    is_pin = true;
                    if (const auto it = state.ref_origins.find(p.symbol);
                        it != state.ref_origins.end()) {
                        TrackedPlace resolved = it->second;
                        resolved.steps.insert(resolved.steps.end(), p.steps.begin() + 1,
                                              p.steps.end());
                        origin = std::move(resolved);
                    }
                } else {
                    origin = p;
                    is_pin = state.find_overlap(p) != nullptr;
                }
            } else {
                const Expr* cur = &target;
                while ((cur->kind == Expr::Member || cur->kind == Expr::Index) &&
                       !cur->args.empty() && cur->args[0]) {
                    for (size_t k = 1; k < cur->args.size(); ++k) {
                        if (cur->args[k]) {
                            eval_expr_ext(*cur->args[k], state, emit_diags);
                        }
                    }
                    cur = cur->args[0].get();
                }
                if (cur->kind == Expr::Dereference && !cur->args.empty() && cur->args[0] &&
                    cur->type.form != Type::Owner) {
                    const ExprValue base = eval_expr_ext(*cur->args[0], state, emit_diags);
                    is_pin = base.is_pin_ref;
                    origin = base.ref_origin;
                } else {
                    eval_expr_ext(target, state, emit_diags);
                }
            }
            if (!e.type.element ||
                !is_pin_kind_unsafe_for_move(classify_type(program, fixed, *e.type.element, &fn))) {
                is_pin = false;
            }
            return {is_pin, origin};
        }
        case Expr::Move: {
            if (e.args.empty() || !e.args[0]) {
                return {};
            }
            const Expr& target = *e.args[0];
            // P2: Moving a Fixed/MaybeFixed value out of an `own T` box is always illegal.
            if (rooted_inside_own(target) &&
                is_pin_kind_unsafe_for_move(classify_type(program, fixed, target.type, &fn))) {
                if (emit_diags) {
                    emit(diagnostic_rules::pin_own_unbox, e.span,
                         "cannot move 'fixed' value out of 'own " + target.type.name.str() +
                             "'; drop or overwrite in place instead",
                         "pin.move",
                         "An 'own' allocation may hold a self-referential frame whose heap "
                         "address must stay fixed until in-place overwrite or drop.",
                         target.text);
                }
                return {};
            }
            TrackedPlace p;
            if (extract_tracked_place(target, state, p, false)) {
                check_tracked_place_move(target, p, e.span, state, emit_diags);
                return {};
            }
            // Dereference through pin-ref expression `*get_pin_ref()` or `(*get_pin_ref()).op`.
            const Expr* cur = &target;
            while ((cur->kind == Expr::Member || cur->kind == Expr::Index) &&
                   !cur->args.empty() && cur->args[0]) {
                for (size_t k = 1; k < cur->args.size(); ++k) {
                    if (cur->args[k]) {
                        eval_expr_ext(*cur->args[k], state, emit_diags);
                    }
                }
                cur = cur->args[0].get();
            }
            if (cur->kind == Expr::Dereference && !cur->args.empty() && cur->args[0]) {
                const ExprValue base = eval_expr_ext(*cur->args[0], state, emit_diags);
                if (base.is_pin_ref &&
                    is_pin_kind_unsafe_for_move(classify_type(program, fixed, target.type, &fn))) {
                    if (emit_diags) {
                        emit(diagnostic_rules::pin_move, e.span,
                             "cannot move pinned value through reference", "pin.move",
                             "Values behind a pinned '&mut' cannot be moved or swapped out.",
                             target.text);
                    }
                }
                return {};
            }
            eval_expr_ext(target, state, emit_diags);
            return {};
        }
        case Expr::Await: {
            if (!e.yield_value && !e.args.empty() && e.args[0]) {
                const Expr& op = *e.args[0];
                // P1: Only place operands (`op.is_place`) must resolve to tracked storage;
                // rvalues (`await f()`, `await move x`, `await try g()`) live in frame slots.
                if (op.is_place) {
                    TrackedPlace p;
                    if (extract_tracked_place(op, state, p, true, true)) {
                        record_pinning_place(std::move(p), e.span, state);
                    } else {
                        if (op.kind == Expr::Name && op.symbol >= 0 &&
                            (state.pin_refs.contains(op.symbol) ||
                             state.ref_origins.contains(op.symbol))) {
                            // awaiting via deref of a tracked pin-ref is fine
                        } else if (emit_diags) {
                            emit(diagnostic_rules::pin_untracked, op.span,
                                 "cannot pin value reached through non-tracked place (indexing, "
                                 "interior cell, or unpinned '&mut')",
                                 "pin.await",
                                 "Only stack locals, structural fields/arrays, and 'own' "
                                 "dereferences keep a fixed address across awaits.",
                                 op.text);
                        }
                        eval_expr_ext(op, state, emit_diags);
                    }
                } else {
                    eval_expr_ext(op, state, emit_diags);
                }
            } else {
                for (const auto& a : e.args) {
                    if (a) {
                        eval_expr_ext(*a, state, emit_diags);
                    }
                }
            }
            return {};
        }
        case Expr::Call:
        case Expr::MethodCall: {
            const Function* callee = resolve_callee(e);
            const size_t n = e.args.size();
            std::vector<ExprValue> arg_vals(n);

            // Evaluate arguments (respecting two-phase `operands_first` evaluation order when set).
            auto eval_arg = [&](size_t i) {
                if (i >= n || !e.args[i]) {
                    return;
                }
                const Expr& arg = *e.args[i];
                const bool param_pins = is_pin_parameter(program, lookup, overrides, callee, i, &e);
                if (param_pins) {
                    if (arg.kind == Expr::Borrow && !arg.args.empty() && arg.args[0]) {
                        const Expr& place_expr = *arg.args[0];
                        TrackedPlace p;
                        if (extract_tracked_place(place_expr, state, p, true, true)) {
                            std::optional<TrackedPlace> origin = p;
                            if (!p.steps.empty() &&
                                p.steps[0].kind == PlaceStep::Kind::DerefPinRef) {
                                if (const auto it = state.ref_origins.find(p.symbol);
                                    it != state.ref_origins.end()) {
                                    TrackedPlace resolved = it->second;
                                    resolved.steps.insert(resolved.steps.end(), p.steps.begin() + 1,
                                                          p.steps.end());
                                    origin = std::move(resolved);
                                }
                            }
                            if (is_pin_kind_unsafe_for_move(
                                    classify_type(program, fixed, place_expr.type, &fn))) {
                                record_pinning_place(std::move(p), arg.span, state);
                            }
                            arg_vals[i] = {true, std::move(origin)};
                            return;
                        }
                        const ExprValue val = eval_expr_ext(arg, state, emit_diags);
                        if (val.is_pin_ref || val.ref_origin) {
                            if (val.ref_origin &&
                                is_pin_kind_unsafe_for_move(
                                    classify_type(program, fixed, place_expr.type, &fn))) {
                                record_pinning_place(*val.ref_origin, arg.span, state);
                            }
                            arg_vals[i] = {true, val.ref_origin};
                            return;
                        }
                        if (emit_diags) {
                            emit(diagnostic_rules::pin_untracked, arg.span,
                                 "cannot pin value reached through non-tracked place (indexing, "
                                 "interior cell, or unpinned '&mut')",
                                 "pin.call",
                                 "Pinning requires a tracked local, field, fixed array slot, or "
                                 "'own' allocation.",
                                 place_expr.text);
                        }
                        return;
                    }
                    // Passing an existing `&mut T` variable to a `pin` parameter requires a pin-ref
                    // or a tracked alias origin (`if let r = &mut s { r.pin_touch(); }`).
                    const ExprValue val = eval_expr_ext(arg, state, emit_diags);
                    if (val.is_pin_ref || val.ref_origin) {
                        if (val.ref_origin &&
                            is_pin_kind_unsafe_for_move(classify_type(
                                program, fixed, arg.type.element ? *arg.type.element : arg.type,
                                &fn))) {
                            record_pinning_place(*val.ref_origin, arg.span, state);
                        }
                        if (arg.kind == Expr::Name && arg.symbol >= 0) {
                            state.pin_refs.try_emplace(arg.symbol, PinRefInfo{arg.span});
                        }
                        arg_vals[i] = {true, val.ref_origin};
                        return;
                    }
                    if (emit_diags &&
                        is_pin_kind_unsafe_for_move(classify_type(
                            program, fixed, arg.type.element ? *arg.type.element : arg.type, &fn))) {
                        emit(diagnostic_rules::pin_untracked, arg.span,
                             "cannot pin value reached through non-tracked place (indexing, "
                             "interior cell, or unpinned '&mut')",
                             "pin.call",
                             "An unpinned '&mut' reference cannot be promoted into a 'pin' "
                             "parameter.",
                             arg.text);
                    }
                    return;
                }

                // Non-`pin` parameter:
                const ExprValue val = eval_expr_ext(arg, state, emit_diags);
                arg_vals[i] = val;

                // By-value pass of a pinned place (or `*own_box` of Fixed/MaybeFixed) without
                // explicit `Expr::Move` wrapper: enforce base no-move and P2.
                if (callee && i < callee->parameters.size() &&
                    callee->parameters[i].type.form != Type::SharedReference &&
                    callee->parameters[i].type.form != Type::MutableReference &&
                    arg.kind != Expr::Move) {
                    if (rooted_inside_own(arg) &&
                        is_pin_kind_unsafe_for_move(classify_type(program, fixed, arg.type, &fn))) {
                        if (emit_diags) {
                            emit(diagnostic_rules::pin_own_unbox, arg.span,
                                 "cannot move 'fixed' value out of 'own " + arg.type.name.str() +
                                     "'; drop or overwrite in place instead",
                                 "pin.move",
                                 "An 'own' allocation may hold a self-referential frame whose "
                                 "heap address must stay fixed until in-place overwrite or drop.",
                                 arg.text);
                        }
                        return;
                    }
                    TrackedPlace moved;
                    if (extract_tracked_place(arg, state, moved, false)) {
                        check_tracked_place_move(arg, moved, arg.span, state, emit_diags);
                        return;
                    }
                }

                // P4: storing `&mut Fixed` pin-ref into a generic value parameter (`T = &mut Op`,
                // e.g. `select_refs(&mut a, &mut b)`) is forbidden.
                if (val.is_pin_ref && callee && i < callee->parameters.size() &&
                    callee->parameters[i].type.form == Type::Parameter) {
                    if (emit_diags) {
                        emit(diagnostic_rules::pin_store_ref, arg.span,
                             "cannot store a pinned reference inside a struct, enum, closure, or "
                             "generic value argument",
                             "pin.store-ref",
                             "Generic value parameters may store references out of flow tracking.",
                             arg.text);
                    }
                    return;
                }

                // Base no-move: passing a pin-ref to a non-`pin` `&mut` parameter (`memory::replace`).
                if (val.is_pin_ref && arg.type.form == Type::MutableReference && arg.type.element &&
                    is_pin_kind_unsafe_for_move(
                        classify_type(program, fixed, *arg.type.element, &fn))) {
                    if (emit_diags) {
                        const std::string param_name =
                            callee && i < callee->parameters.size() ? callee->parameters[i].name
                                                                    : std::to_string(i);
                        emit(diagnostic_rules::pin_non_pin_mut, arg.span,
                             "cannot pass pinned '&mut " + arg.type.element->name.str() +
                                 "' to non-pin parameter '" + param_name +
                                 "'; callee could replace or swap the value",
                             "pin.non-pin-mut",
                             "Non-pin '&mut' parameters allow swapping or replacing the referent.",
                             arg.text);
                    }
                }
            };

            if (e.operands_first && n > 1) {
                for (size_t i = 1; i < n; ++i) {
                    eval_arg(i);
                }
                eval_arg(0);
            } else {
                for (size_t i = 0; i < n; ++i) {
                    eval_arg(i);
                }
            }

            // P3: propagate pin-ref through `from` returned `&mut R` (or `&mut R?` / `&mut R fails E`).
            const Type* ret_mut = &e.type;
            if ((ret_mut->form == Type::Optional || ret_mut->form == Type::Result) &&
                ret_mut->element) {
                ret_mut = ret_mut->element.get();
            }
            if (ret_mut->form == Type::MutableReference && ret_mut->element &&
                is_pin_kind_unsafe_for_move(classify_type(program, fixed, *ret_mut->element, &fn))) {
                auto src_pinned = [&](size_t idx) {
                    return idx < arg_vals.size() && arg_vals[idx].is_pin_ref;
                };
                bool any_pin = e.borrow_source && src_pinned(*e.borrow_source);
                if (!any_pin && e.borrow_sources_more) {
                    any_pin = std::ranges::any_of(*e.borrow_sources_more, src_pinned);
                }
                std::optional<TrackedPlace> ret_origin;
                if (e.borrow_source && *e.borrow_source < arg_vals.size() &&
                    arg_vals[*e.borrow_source].ref_origin && !e.borrow_sources_more) {
                    ret_origin = arg_vals[*e.borrow_source].ref_origin;
                }
                if (any_pin) {
                    return {true, ret_origin};
                }
                return {false, ret_origin};
            }
            return {};
        }
        case Expr::Name: {
            if (e.symbol < 0) {
                return {};
            }
            const bool is_pin = state.pin_refs.contains(e.symbol);
            const auto orig_it = state.ref_origins.find(e.symbol);
            return {is_pin, orig_it != state.ref_origins.end()
                                ? std::optional<TrackedPlace>(orig_it->second)
                                : std::nullopt};
        }
        case Expr::Initializer:
        case Expr::Variant:
        case Expr::ArrayLiteral:
        case Expr::ArrayRepeat: {
            for (const auto& a : e.args) {
                if (a && eval_expr(*a, state, emit_diags)) {
                    // P4: pin-ref cannot be stored inside struct/enum/tuple/array literal.
                    if (emit_diags) {
                        emit(diagnostic_rules::pin_store_ref, a->span,
                             "cannot store a pinned reference inside a struct, enum, closure, or "
                             "generic value argument",
                             "pin.store-ref",
                             "Pinned references are scoped to flow-tracked bindings and calls.",
                             a->text);
                    }
                }
            }
            return {};
        }
        case Expr::New: {
            // Check closure captures: closures lifting &mut pin-ref violate P4; `[move p]` on
            // pinned `p` violates base no-move.
            for (const auto& a : e.args) {
                if (a && eval_expr(*a, state, emit_diags)) {
                    if (emit_diags) {
                        emit(diagnostic_rules::pin_store_ref, a->span,
                             "cannot store a pinned reference inside a struct, enum, closure, or "
                             "generic value argument",
                             "pin.store-ref",
                             "Closures cannot capture pinned '&mut' references.", a->text);
                    }
                }
            }
            return {};
        }
        case Expr::Match: {
            bool scrutinee_pin = false;
            TrackedPlace scrutinee_place;
            bool has_scrutinee_place = false;
            if (!e.args.empty() && e.args[0]) {
                const ExprValue scrut_val = eval_expr_ext(*e.args[0], state, emit_diags);
                scrutinee_pin = scrut_val.is_pin_ref;
                const Expr* target =
                    (e.args[0]->kind == Expr::Borrow && !e.args[0]->args.empty() &&
                     e.args[0]->args[0])
                        ? e.args[0]->args[0].get()
                        : e.args[0].get();
                has_scrutinee_place =
                    extract_tracked_place(*target, state, scrutinee_place, true);
                if (has_scrutinee_place && scrutinee_place.steps.empty() && scrut_val.ref_origin &&
                    target->type.form == Type::MutableReference) {
                    scrutinee_place = *scrut_val.ref_origin;
                } else if (!has_scrutinee_place && scrut_val.ref_origin) {
                    scrutinee_place = *scrut_val.ref_origin;
                    has_scrutinee_place = true;
                }
                if (has_scrutinee_place && state.find_overlap(scrutinee_place)) {
                    scrutinee_pin = true;
                }
            }
            FlowState joined = state;
            for (const auto& arm : e.arms) {
                if (!arm) {
                    continue;
                }
                FlowState arm_state = state;
                bind_arm_patterns(*arm, scrutinee_pin, has_scrutinee_place ? &scrutinee_place : nullptr,
                                  arm_state);
                if (arm->guard) {
                    eval_expr_ext(*arm->guard, arm_state, emit_diags);
                }
                if (arm->expr) {
                    eval_expr_ext(*arm->expr, arm_state, emit_diags);
                }
                if (arm->body) {
                    walk_stmt(*arm->body, arm_state, emit_diags);
                }
                joined.join_from(arm_state);
            }
            state = std::move(joined);
            return {};
        }
        default:
            for (const auto& a : e.args) {
                if (a) {
                    eval_expr_ext(*a, state, emit_diags);
                }
            }
            return {};
        }
    }

    void apply_if_let_binding(const Stmt& st, bool scrutinee_pin,
                              const TrackedPlace* scrutinee_place, FlowState& state) {
        if (st.symbol < 0) {
            return;
        }
        symbol_types[st.symbol] = st.type;
        symbol_names[st.symbol] = st.name.str();
        if (st.type.form == Type::MutableReference && st.type.element &&
            is_pin_kind_unsafe_for_move(
                classify_type(program, fixed, *st.type.element, &fn))) {
            if (scrutinee_pin) {
                state.pin_refs.try_emplace(st.symbol, PinRefInfo{st.span});
            }
            if (scrutinee_place) {
                state.ref_origins.insert_or_assign(st.symbol, *scrutinee_place);
            }
        }
    }

    void bind_arm_patterns(const MatchArm& arm, bool scrutinee_pin,
                           const TrackedPlace* scrutinee_place, FlowState& arm_state) {
        const size_t n = std::min(arm.symbols.size(), arm.types.size());
        for (size_t i = 0; i < n; ++i) {
            const int sym = arm.symbols[i];
            if (sym < 0) {
                continue;
            }
            symbol_types[sym] = arm.types[i];
            if (i < arm.bindings.size()) {
                symbol_names[sym] = arm.bindings[i];
            }
            if (arm.types[i].form == Type::MutableReference && arm.types[i].element &&
                is_pin_kind_unsafe_for_move(
                    classify_type(program, fixed, *arm.types[i].element, &fn))) {
                if (scrutinee_pin) {
                    arm_state.pin_refs.try_emplace(sym, PinRefInfo{arm.span});
                }
                if (scrutinee_place) {
                    arm_state.ref_origins.insert_or_assign(sym, *scrutinee_place);
                }
            }
        }
    }

    void walk_stmt(const Stmt& st, FlowState& state, bool emit_diags) {
        const bool prev_unsafe = in_unsafe_block;
        if (st.kind == Stmt::Block && st.unsafe_block) {
            in_unsafe_block = true;
        }
        switch (st.kind) {
        case Stmt::Block:
            for (const auto& sub : st.statements) {
                if (sub) {
                    walk_stmt(*sub, state, emit_diags);
                }
            }
            break;
        case Stmt::Binding:
            if (st.symbol >= 0) {
                symbol_types[st.symbol] = st.type;
                symbol_names[st.symbol] = st.name.str();
            }
            if (st.expr) {
                const ExprValue init_val = eval_expr_ext(*st.expr, state, emit_diags);
                if (st.symbol >= 0 && st.type.form == Type::MutableReference) {
                    if (init_val.is_pin_ref) {
                        state.pin_refs.try_emplace(st.symbol, PinRefInfo{st.span});
                    }
                    if (init_val.ref_origin) {
                        state.ref_origins.insert_or_assign(st.symbol, *init_val.ref_origin);
                    }
                }
            }
            break;
        case Stmt::Assign: {
            auto finish_assign = [&](bool has_lhs, const TrackedPlace& lhs,
                                     const ExprValue& rhs_val) {
                const bool local_mut_ref =
                    st.place && st.place->kind == Expr::Name && st.place->symbol >= 0 &&
                    st.place->type.form == Type::MutableReference;
                if (local_mut_ref) {
                    const int sym = st.place->symbol;
                    if (rhs_val.is_pin_ref) {
                        state.pin_refs.insert_or_assign(sym, PinRefInfo{st.span});
                    } else {
                        state.pin_refs.erase(sym);
                    }
                    if (rhs_val.ref_origin) {
                        state.ref_origins.insert_or_assign(sym, *rhs_val.ref_origin);
                    } else {
                        state.ref_origins.erase(sym);
                    }
                } else if (rhs_val.is_pin_ref && emit_diags) {
                    emit(diagnostic_rules::pin_store_ref, st.expr ? st.expr->span : st.span,
                         "cannot store a pinned reference inside a struct, enum, closure, or "
                         "generic value argument",
                         "pin.store-ref",
                         "Pinned references are scoped to flow-tracked bindings and calls.",
                         st.expr ? st.expr->text : (st.place ? st.place->text : st.name.str()));
                }
                if (has_lhs) {
                    // Overwriting `p = expr` drops old `p` in place before writing `expr`,
                    // clearing pin!
                    state.clear_place(lhs);
                }
            };
            if (st.value_first) {
                const ExprValue rhs_val =
                    st.expr ? eval_expr_ext(*st.expr, state, emit_diags) : ExprValue{};
                TrackedPlace lhs;
                const bool has_lhs = st.place && extract_tracked_place(*st.place, state, lhs, true);
                if (!has_lhs && st.place) {
                    eval_expr_ext(*st.place, state, emit_diags);
                }
                finish_assign(has_lhs, lhs, rhs_val);
            } else {
                TrackedPlace lhs;
                const bool has_lhs = st.place && extract_tracked_place(*st.place, state, lhs, true);
                if (!has_lhs && st.place) {
                    eval_expr_ext(*st.place, state, emit_diags);
                }
                const ExprValue rhs_val =
                    st.expr ? eval_expr_ext(*st.expr, state, emit_diags) : ExprValue{};
                finish_assign(has_lhs, lhs, rhs_val);
            }
            break;
        }
        case Stmt::Expression:
        case Stmt::Discard:
        case Stmt::Return:
            if (st.expr) {
                eval_expr(*st.expr, state, emit_diags);
            }
            break;
        default:
            if (st.condition) {
                eval_expr(*st.condition, state, emit_diags);
            }
            if (st.expr) {
                eval_expr(*st.expr, state, emit_diags);
            }
            break;
        }
        in_unsafe_block = prev_unsafe;
    }

    void run_block(const borrow_cfg::Forward& cfg, const borrow_cfg::ForwardBlock& blk,
                   FlowState& state, bool emit_diags) {
        const bool prev_unsafe = in_unsafe_block;
        if (blk.stmt && blk.stmt->kind == Stmt::Block && blk.stmt->unsafe_block) {
            in_unsafe_block = true;
        }
        for (const auto& step : cfg.block_steps(static_cast<uint32_t>(&blk - cfg.blocks.data()))) {
            switch (step.kind) {
            case borrow_cfg::Step::Simple:
                if (step.stmt) {
                    walk_stmt(*step.stmt, state, emit_diags);
                }
                break;
            case borrow_cfg::Step::Enter:
                if (step.stmt) {
                    if (step.stmt->kind == Stmt::Block && step.stmt->unsafe_block) {
                        in_unsafe_block = true;
                    }
                    const Expr* scrutinee = nullptr;
                    if (step.stmt->kind == Stmt::Match && step.stmt->expr &&
                        step.stmt->expr->kind == Expr::Match && !step.stmt->expr->args.empty()) {
                        scrutinee = step.stmt->expr->args[0].get();
                    } else if (step.stmt->condition) {
                        scrutinee = step.stmt->condition.get();
                    } else {
                        scrutinee = step.stmt->expr.get();
                    }
                    if (scrutinee) {
                        const ExprValue scrut_val = eval_expr_ext(*scrutinee, state, emit_diags);
                        bool scrut_pin = scrut_val.is_pin_ref;
                        if (step.stmt->kind == Stmt::Match || step.stmt->kind == Stmt::IfLet) {
                            const Expr* target =
                                (scrutinee->kind == Expr::Borrow && !scrutinee->args.empty() &&
                                 scrutinee->args[0])
                                    ? scrutinee->args[0].get()
                                    : scrutinee;
                            TrackedPlace scrut_place;
                            bool has_scrut = extract_tracked_place(*target, state, scrut_place, true);
                            if (has_scrut && scrut_place.steps.empty() && scrut_val.ref_origin &&
                                target->type.form == Type::MutableReference) {
                                scrut_place = *scrut_val.ref_origin;
                            } else if (!has_scrut && scrut_val.ref_origin) {
                                scrut_place = *scrut_val.ref_origin;
                                has_scrut = true;
                            }
                            if (has_scrut && state.find_overlap(scrut_place)) {
                                scrut_pin = true;
                            }
                            last_match_scrutinee_pin = scrut_pin;
                            last_match_scrutinee_place =
                                has_scrut ? std::optional<TrackedPlace>(scrut_place) : std::nullopt;
                        }
                    }
                }
                break;
            case borrow_cfg::Step::ArmGuard:
                if (step.arm) {
                    bind_arm_patterns(*step.arm, last_match_scrutinee_pin,
                                      last_match_scrutinee_place ? &*last_match_scrutinee_place
                                                                 : nullptr,
                                      state);
                    if (step.arm->guard) {
                        eval_expr(*step.arm->guard, state, emit_diags);
                    }
                }
                break;
            case borrow_cfg::Step::ArmExpr:
                if (step.arm) {
                    bind_arm_patterns(*step.arm, last_match_scrutinee_pin,
                                      last_match_scrutinee_place ? &*last_match_scrutinee_place
                                                                 : nullptr,
                                      state);
                    if (step.arm->expr) {
                        eval_expr(*step.arm->expr, state, emit_diags);
                    }
                }
                break;
            case borrow_cfg::Step::Close:
                if (step.scope < cfg.scope_counts.size()) {
                    const auto syms = cfg.scope_symbols(step.scope);
                    const size_t limit = std::min(static_cast<size_t>(step.count), syms.size());
                    for (size_t i = 0; i < limit; ++i) {
                        state.erase_symbol(syms[i]);
                    }
                }
                break;
            case borrow_cfg::Step::Return:
                if (step.stmt && step.stmt->expr) {
                    eval_expr(*step.stmt->expr, state, emit_diags);
                }
                break;
            case borrow_cfg::Step::Prune:
                in_unsafe_block = prev_unsafe;
                break;
            case borrow_cfg::Step::ClearHeld:
            case borrow_cfg::Step::End:
                break;
            }
        }
        in_unsafe_block = prev_unsafe;
    }

    bool last_match_scrutinee_pin = false;
    std::optional<TrackedPlace> last_match_scrutinee_place;
};

} // namespace

FixedIndex compute_fixed_types(const Program& program) {
    FixedIndex index;
    std::vector<const Structure*> all_structs;
    std::vector<const Enumeration*> all_enums;

    auto note_struct = [&](const Structure* st) {
        if (!st) {
            return;
        }
        all_structs.push_back(st);
        const Function* async_src = st->async_fn ? st->async_fn
                                                 : (st->instance_of ? st->instance_of->async_fn : nullptr);
        if ((async_src && !async_src->generator) || has_task_fixed_ann(st->annotations) ||
            (st->instance_of && has_task_fixed_ann(st->instance_of->annotations))) {
            index.fixed_structs.insert(st);
        }
    };
    auto note_enum = [&](const Enumeration* en) {
        if (!en) {
            return;
        }
        all_enums.push_back(en);
        if (has_task_fixed_ann(en->annotations) ||
            (en->instance_of && has_task_fixed_ann(en->instance_of->annotations))) {
            index.fixed_enums.insert(en);
        }
    };

    for (const auto& u : program.units) {
        if (!u) {
            continue;
        }
        for (const auto& s : u->module.structures) {
            note_struct(&s);
        }
        for (const auto& e : u->module.enumerations) {
            note_enum(&e);
        }
    }
    for (const auto& s : program.structure_instances) {
        note_struct(s.get());
    }
    for (const auto& s : program.tuple_structures) {
        note_struct(s.get());
    }
    for (const auto& s : program.closure_environments) {
        note_struct(s.get());
    }
    for (const auto& e : program.enumeration_instances) {
        note_enum(e.get());
    }
    for (const auto& e : program.result_shapes) {
        note_enum(e.get());
    }

    bool changed = true;
    while (changed) {
        changed = false;
        for (const Structure* st : all_structs) {
            if (st->c_opaque || index.fixed_structs.contains(st)) {
                continue;
            }
            for (const auto& f : st->fields) {
                if (is_fixed_step(program, index.fixed_structs, index.fixed_enums, f.type)) {
                    index.fixed_structs.insert(st);
                    changed = true;
                    break;
                }
            }
        }
        for (const Enumeration* en : all_enums) {
            if (index.fixed_enums.contains(en)) {
                continue;
            }
            for (const auto& v : en->variants) {
                if (v.inactive) {
                    continue;
                }
                const bool hit = std::ranges::any_of(v.fields, [&](const Field& f) {
                    return is_fixed_step(program, index.fixed_structs, index.fixed_enums, f.type);
                });
                if (hit) {
                    index.fixed_enums.insert(en);
                    changed = true;
                    break;
                }
            }
        }
    }
    return index;
}

bool is_fixed_type(const Program& program, const FixedIndex& index, const Type& type) {
    return is_fixed_step(program, index.fixed_structs, index.fixed_enums, type);
}

PinKind classify_type(const Program& program, const FixedIndex& index, const Type& type,
                      const Function* current_fn) {
    if (is_fixed_type(program, index, type)) {
        return PinKind::Fixed;
    }
    if (current_fn) {
        std::unordered_set<const void*> visiting;
        if (contains_maybe_fixed_param(program, index, type, current_fn, nullptr, nullptr, visiting,
                                       0)) {
            return PinKind::MaybeFixed;
        }
    }
    return PinKind::NonFixed;
}

std::vector<std::string> audit_fixed_mut_methods(const Program& program,
                                                 const PinParamOverride* overrides) {
    const FixedIndex index = compute_fixed_types(program);
    const FnLookup lookup = build_fn_lookup(program);
    std::vector<std::string> out;
    for (const auto& u : program.units) {
        if (!u) {
            continue;
        }
        for (const auto& f : u->module.functions) {
            if (!f.receiver || f.parameters.empty() ||
                f.parameters[0].type.form != Type::MutableReference ||
                !f.parameters[0].type.element) {
                continue;
            }
            if (is_pin_parameter(program, lookup, overrides, &f, 0)) {
                continue;
            }
            if (classify_type(program, index, *f.parameters[0].type.element, &f) !=
                PinKind::NonFixed) {
                out.push_back(u->module.name + "::" + f.name);
            }
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

size_t check_pinning(Program& program, Source& root_source, const PinParamOverride* overrides) {
    (void)root_source;
    const FixedIndex index = compute_fixed_types(program);
    const FnLookup lookup = build_fn_lookup(program);
    size_t total_emitted = 0;

    for (const auto& unit : program.units) {
        if (!unit || !unit->source || unit->snapshot_hydrated) {
            continue;
        }
        Source& src = *unit->source;
        const size_t before = src.diagnostics.size();

        // P5: Fixed types cannot implement or promise Copy or Plain.
        for (const auto& st : unit->module.structures) {
            if (!index.fixed_structs.contains(&st)) {
                continue;
            }
            const bool bad_copy =
                st.promised_copy || st.promised_plain || !st.copy_needs.empty() ||
                !st.plain_needs.empty() || lookup.copy_or_plain_nominals.contains(st.name) ||
                lookup.copy_or_plain_nominals.contains(unit->module.name + "." + st.name);
            if (bad_copy) {
                auto d = diagnostic_rules::error(
                    src, diagnostic_rules::pin_copy_trait, st.span,
                    "fixed type '" + st.name + "' cannot implement 'Copy' or 'Plain'", "pin.trait",
                    "Self-referential async frames and '@task::fixed' types must remain at a "
                    "single address and cannot be bitwise copied.");
                if (d.facts) {
                    d.facts->place = st.name;
                }
                src.diagnostics.push_back(std::move(d));
            }
        }
        for (const auto& en : unit->module.enumerations) {
            if (!index.fixed_enums.contains(&en)) {
                continue;
            }
            const bool bad_copy =
                en.promised_copy || en.promised_plain || !en.copy_needs.empty() ||
                !en.plain_needs.empty() || lookup.copy_or_plain_nominals.contains(en.name) ||
                lookup.copy_or_plain_nominals.contains(unit->module.name + "." + en.name);
            if (bad_copy) {
                auto d = diagnostic_rules::error(
                    src, diagnostic_rules::pin_copy_trait, en.span,
                    "fixed enum '" + en.name + "' cannot implement 'Copy' or 'Plain'", "pin.trait",
                    "Fixed enums holding immovable values cannot be bitwise copied.");
                if (d.facts) {
                    d.facts->place = en.name;
                }
                src.diagnostics.push_back(std::move(d));
            }
        }

        // Flow-sensitive per-function CFG verification (P1-P4 + base no-move).
        for (const auto& f : unit->module.functions) {
            if (f.poisoned || f.partial_body || f.summary_skipped || f.lazy_body.end != 0 ||
                f.c_abi == Function::CAbi::Extern || f.builtin) {
                continue;
            }
            FunctionPinChecker checker(program, index, lookup, overrides, src, f);
            checker.run();
        }
        for (const auto& fp : unit->module.synthesized_methods) {
            if (!fp || fp->poisoned || fp->partial_body || fp->summary_skipped ||
                fp->lazy_body.end != 0 || fp->c_abi == Function::CAbi::Extern || fp->builtin) {
                continue;
            }
            FunctionPinChecker checker(program, index, lookup, overrides, src, *fp);
            checker.run();
        }
        total_emitted += src.diagnostics.size() - before;
    }
    return total_emitted;
}

} // namespace crux::pinning
