#include "borrow/engine.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "borrow/flow_state.h"
#include "borrow/loan_set.h"
#include "borrow/options.h"
#include "borrow/places.h"
#include "borrow/receiver_views.h"
#include "borrow/work.h"
#include "borrow_cfg.hpp"
#include "borrow_facts.hpp"
#include "diagnostic_rules.hpp"
#include "language/lang_items.h"
#include "model/arena.h"
#include "model/ast.h"
#include "model/borrow_traits.h"
#include "model/declarations.h"
#include "model/function.h"
#include "model/program.h"
#include "model/type.h"
#include "model/unit.h"
#include "sema/linear.h"
#include "source/source_file.h"
#include "source/span.h"
#include "syntax/identifier.h"
#include "typed_walk.hpp"

namespace crux::borrow_internal {

Value BorrowChecker::expression(const Expr& e, State& state, bool inspect) {
    if (!state.reachable()) {
        return unknown(e.type);
    }
    if (e.instance_call) {
        generic_results.call(e);
    }
    if (e.type.form == Type::Array) {
        generic_results.storage(e.type);
    }
    size_t held = state.held().size();
    auto held_results = state.held_results();
    auto value = evaluate(e, state, inspect);
    if (!state.reachable()) {
        state.clear_held();
        state.set_held_results({});
        return value;
    }
    if (state.held().size() < held) {
        throw std::logic_error("internal error: borrowing temporary stack imbalance");
    }
    state.truncate_held(held);
    if (!inspect && !value.results.empty()) {
        if (any_result(e.type, value.results)) {
            held_results.definite = true;
        } else if (!function.generics.empty()) {
            for (const auto& path : value.results) {
                const auto* at =
                    summary(path) ? summary_types[path.back()] : type_at(e.type, path, 0);
                if (at && (summary(path) || at->form == Type::Parameter)) {
                    generic_results.hold(*at, held_results.slots);
                }
            }
        }
    }
    state.set_held_results(held_results);
    if (e.type.contains_borrow()) {
        retain(state, value);
    }
    touch_referents(state, borrow_cfg::chain_root(e));
    prune(state, liveness->after(&e));
    return value;
}

void BorrowChecker::suggest_argument_move(const Expr& e, const State& state, const char* message) const {
    if (!current_call || !state.reachable()) {
        return;
    }
    const auto& args = current_call->args;
    const auto argument =
        std::ranges::find_if(args, [&](const auto& arg) { return arg.get() == &e; });
    if (argument == args.end()) {
        return;
    }
    const Expr* root = &e;
    bool deref_root = false;
    const bool direct_field = e.kind == Expr::Member && e.is_place && e.args.size() == 1;
    if (direct_field) {
        root = e.args.front().get();
        if (root->kind == Expr::Dereference && root->is_place && root->args.size() == 1 &&
            (root->args.front()->type.reference() ||
             root->args.front()->type.form == Type::Owner)) {
            root = root->args.front().get();
            deref_root = true;
        }
    }
    if (root->kind != Expr::Name || !root->link_name.empty() || root->symbol < 0 ||
        !valid_identifier(root->text) || (direct_field && !valid_identifier(e.text))) {
        return;
    }
    const auto place = direct_field ? root->text + "." + e.text : root->text;
    const bool valid_span = e.span.start < e.span.end && e.span.end <= source.text.size();
    const std::string_view written =
        valid_span
            ? std::string_view(source.text).substr(e.span.start, e.span.end - e.span.start)
            : std::string_view{};
    if (deref_root && written != place) {
        return;
    }
    auto diagnostic = diagnostic_rules::error(
        source, diagnostic_rules::consume_argument, e.span, message, "pass-by-value",
        "Use `move` only if the caller can give up this value.");
    auto& facts = *diagnostic.facts;
    facts.place = place;
    if (receiver_views && current_call->dyn_slot == -1) {
        const auto [unit, callee] = receiver_views->callee(*current_call);
        const auto index = static_cast<size_t>(argument - args.begin());
        if (callee && unit < program.units.size() && index < callee->parameters.size()) {
            const auto* declaration = program.units[unit]->source;
            const auto span = callee->parameters[index].span;
            if (declaration && span.start < span.end && span.end <= declaration->text.size()) {
                facts.origin.push_back({"contract", declaration->locate(span),
                                        "this parameter takes its argument by value"});
            }
        }
    }
    bool can_suggest = receiver_views && !checking_guard && current_call->dyn_slot == -1 &&
                       !current_call->operands_first && !registering_defer &&
                       e.span.start > current_call->span.start &&
                       e.span.end <= current_call->span.end && valid_span &&
                       !e.type.contains_borrow() && !deref_root;
    if (can_suggest && direct_field) {
        const auto owner = program.structures->find(root->type.name);
        can_suggest = !root->type.reference() && root->type.form != Type::Owner &&
                      owner != program.structures->end() && !owner->second->has_destructor();
    }
    if (can_suggest) {
        const auto* local = state.local(root->symbol);
        can_suggest = written == place && local && local->status == Local::Ready &&
                      local->moved_fields.empty() &&
                      !place_index.loaned(local_root(root->symbol)) &&
                      isolated_move(e, *root, current_call->span.start);
    }
    if (can_suggest) {
        facts.reviews.push_back(move_edit(e));
    }
    source.fail(std::move(diagnostic));
}

bool BorrowChecker::isolated_move(const Expr& e, const Expr& root, size_t start) const {
    // Liveness tracks holders of loans, not every owner. A second use in
    // this call, a later use, a loop or a write back to the same binding
    // can make a move invalid even when the argument itself is ready.
    const auto encloses = [&](Span span) {
        return span.start <= e.span.start && e.span.end <= span.end;
    };
    for (const auto& instruction : cfg.instructions) {
        const auto* use = instruction.expr;
        // The receiver of a lowered indexing call can be evaluated after
        // its operands, and an indexed store can evaluate its RHS first.
        // In either case an earlier spelling may be a later read.
        if (use && encloses(use->span) &&
            (use->operands_first ||
             (use->kind == Expr::Index && use->type.contains_borrow()))) {
            return false;
        }
        if (use && use != &root && use->kind == Expr::Name && use->symbol == root.symbol &&
            use->span.start >= start) {
            return false;
        }
        const auto* st = instruction.stmt;
        // Lazy defers run in reverse order at exit. The liveness graph omits owner
        // reads, so inspect the deferred body before offering a move at any earlier use.
        if (st && st->kind == Stmt::Defer &&
            instruction.kind == borrow_cfg::Instruction::Before) {
            bool deferred = false;
            typed_walk::walk_reach_stmt_impl(
                *st,
                [&](const Expr& x) {
                    if (x.kind == Expr::Name && x.link_name.empty() &&
                        x.symbol == root.symbol) {
                        deferred = true;
                    }
                },
                [](const Type&) {});
            if (deferred) {
                return false;
            }
        }
        if (st && encloses(st->span) &&
            (st->value_first || st->kind == Stmt::While || st->kind == Stmt::For ||
             st->kind == Stmt::ConstFor ||
             (st->kind == Stmt::Assign && st->place &&
              borrow_cfg::chain_root(*st->place) == root.symbol))) {
            return false;
        }
    }
    return true;
}

void BorrowChecker::reject_discard(const Expr& e, const Local& local, const char* message) const {
    if (e.symbol < 0 || !e.link_name.empty() || !valid_identifier(e.text)) {
        return;
    }
    for (const auto& step : cfg.instructions) {
        const auto* st = step.stmt;
        if (!st || st->kind != Stmt::Discard || st->destructure_end || st->expr.get() != &e) {
            continue;
        }
        auto diagnostic = diagnostic_rules::error(
            source, diagnostic_rules::discard_owner, e.span, message, "discard",
            "Discard consumes the owner. Keep the value if it is still needed or borrowed.");
        auto& facts = *diagnostic.facts;
        binding_origin(facts, e.symbol, "owner '");
        const std::string_view text = source.text;
        if (receiver_views && !checking_guard && !registering_defer && !current_call &&
            !facts.origin.empty() && facts.place == e.text && local.status == Local::Ready &&
            local.moved_fields.empty() && !e.type.contains_borrow() &&
            !place_index.loaned(local_root(e.symbol)) && st->span.start < e.span.start &&
            e.span.start < e.span.end && e.span.end <= text.size() &&
            text.substr(st->span.start).starts_with("discard") &&
            text.substr(e.span.start, e.span.end - e.span.start) == e.text &&
            isolated_move(e, e, st->span.start)) {
            facts.notes.push_back("Write `discard move " + facts.place +
                                  "` only if its lifetime should end here.");
            facts.reviews.push_back(move_edit(e));
        }
        source.fail(std::move(diagnostic));
    }
}

Value BorrowChecker::evaluate(const Expr& e, State& state, bool inspect) {
    charge(1);
    const bool lang_text =
        (e.literal == Expr::Literal::Text || e.literal == Expr::Literal::CText ||
         e.literal == Expr::Literal::WText) &&
        e.type.ref_struct();
    if (e.kind == Expr::Integer && (e.literal == Expr::Literal::Bytes ||
                                    e.literal == Expr::Literal::DirEntries || lang_text)) {
        // L4: `@build::embed` bytes: a shared loan on the static-text root (program
        // lifetime, never written); a text literal's StringView alike (D427, D776), the
        // loan at its one field (`data`, D781: an ordinary ref struct value). SA.5: a
        // `c"..."` / `w"..."` literal's CStr / WStr the same way (D785).
        Value result;
        const Access text{{global_root(static_text_name), {}}, {}, false, true};
        auto reference = borrow(e, text, false, state);
        if (lang_text) {
            reference.at = {0};
        }
        result.references.add(reference);
        return result;
    }
    switch (e.kind) {
    case Expr::Await: {
        // R9 step 3: an operation temporary is consumed; a named one is polled in place
        // (D1058, read here; step 5 makes it the loan holder across the suspension).
        auto value = expression(*e.args[0], state, e.args[0]->is_place);
        if (cancellation && state.reachable()) {
            // The operand has been evaluated; a child polled by value stays there until ready.
            if (!e.args[0]->is_place) {
                check_rollback(e.args[0]->type, value.results, e.span, on_await, -1);
            }
            charge(1 + state.pending().size());
            for (const int id : state.pending()) {
                if (const auto* local = state.local(id)) {
                    check_rollback(local->type, local->pending_results, e.span, on_await, id);
                }
            }
        }
        Value result = unknown(e.type);
        if (!e.args[0]->is_place) {
            result.moves = std::move(value.moves);
        }
        return result;
    }
    case Expr::Try: {
        const auto outer = state.held_results();
        auto value = expression(*e.args[0], state);
        if (!state.reachable()) {
            return unknown(e.type);
        }
        if (!value.results.empty()) {
            state.set_held_results(outer);
            if (may_tag(value, {}, 1)) {
                auto error = projection(value, {1, 0}, *e.args[0]->type.error);
                verify_return(error, e.span);
                check_results(state, e.span, true);
            }
        }
        if (!may_tag(value, {}, 0)) {
            state.set_reachable(false);
            return unknown(e.type);
        }
        auto payload = projection(value, {0, 0}, e.type);
        payload.moves = std::move(value.moves);
        return payload;
    }
    case Expr::Match: {
        const size_t outer_held = state.held().size();
        const auto held_results = state.held_results();
        auto scrutinee = match_scrutinee(e, state);
        if (!state.reachable()) {
            return unknown(e.type);
        }
        state.set_held_results(held_results);
        if (const auto& type = e.args[0]->type;
            type.reference() && type.element->form == Type::Result) {
            discharge(scrutinee, state, e.args[0]->span);
        }
        const auto referent = borrowed_referent(e, scrutinee, state);
        freeze_guards(e, scrutinee);
        state.truncate_held(outer_held);
        auto held = state.held();
        std::optional<State> joined;
        std::optional<Value> value;
        const bool has_struct_pattern = std::any_of(
            e.arms.begin(), e.arms.end(), [](const auto& a) { return a->is_struct_pattern; });
        for (const auto& arm : e.arms) {
            if (!match_arm_possible(e, *arm, scrutinee, has_struct_pattern)) {
                continue;
            }
            FullExprScope arm_expr(*this);
            auto branch = state;
            if (referent) {
                narrow(e, *arm, *referent, branch);
            }
            ++scope;
            for (size_t i = 0; i < arm->symbols.size(); ++i) {
                if (arm->symbols[i] >= 0) {
                    auto payload = match_payload(e, *arm, i, scrutinee, branch);
                    store(branch, arm->symbols[i], arm->types[i], std::move(payload), scope,
                          arm->span);
                }
            }
            prune(branch, liveness->arm(arm.get()));
            if (arm->guard) { // D649: reads / borrows only (E0313 refuses moves)
                guard_expression(*arm, branch);
            }
            if (arm->body && !arm->expr) { // RF2.d.2 (D1068): a leaving block arm
                leaving_arm(*arm->body, branch);
                close(branch, scope, arm->symbols.data(), arm->symbols.size());
                --scope;
                branch.set_held(held);
                branch.set_held_results(held_results);
                joined = joined ? unite(std::move(*joined), branch) : std::move(branch);
                continue;
            }
            // D1107: an `if` arm's straight-line statements run before its value, their
            // bindings in the arm scope (closed with the payload bindings below).
            std::vector<int> arm_locals = arm->symbols;
            if (arm->body) {
                for (const auto& st : arm->body->statements) {
                    if (!st || !branch.reachable()) {
                        continue;
                    }
                    simple(*st, branch, held_results);
                    if (st->kind == Stmt::Binding && st->symbol >= 0) {
                        arm_locals.push_back(st->symbol);
                    }
                }
            }
            auto result = expression(*arm->expr, branch);
            if (arm->terminates) { // D1107: a `never` call value leaves
                branch.set_reachable(false);
            }
            // sp6f2: under the sparse engine the escape summary decides; a hit replays the
            // per-reference scan below (raising nothing = E9000).
            const bool scan = region_checks && branch.reachable() &&
                              (!h_side() || escape_of(result.references).max_scope >= scope);
            for (const auto& reference : scan ? result.references.check() : no_loans()) {
                auto origin =
                    root_scopes.find(loans.at(static_cast<size_t>(reference.loan)).path.root);
                if (origin != root_scopes.end() && origin->second >= scope) {
                    diagnostic_rules::fail(
                        source, diagnostic_rules::borrow_arm_escape, arm->span,
                        e.text.starts_with("if")
                            ? "an `if` expression value cannot borrow a local of its "
                              "arm"
                            : "a match result cannot borrow an arm-local payload",
                        "yield-reference",
                        "Borrow a value declared outside the arm or return an owned value.", {},
                        {{"loan", loans.at(static_cast<size_t>(reference.loan)).span,
                          "the borrowed value originates here"}});
                }
            }
            if (scan && h_side()) {
                throw std::logic_error(
                    "internal error: the replay of a match result check raised nothing");
            }
            close(branch, scope, arm_locals.data(), arm_locals.size());
            --scope;
            branch.set_held(held);
            branch.set_held_results(held_results);
            if (branch.reachable()) {
                value = value ? unite(std::move(*value), result) : std::move(result);
            }
            joined = joined ? unite(std::move(*joined), branch) : std::move(branch);
        }
        if (!joined) {
            state.set_reachable(false);
            return unknown(e.type);
        }
        state = std::move(*joined);
        if (!value) {
            return unknown(e.type);
        }
        value->moves.insert(scrutinee.moves.begin(), scrutinee.moves.end());
        return std::move(*value);
    }
    case Expr::Name: {
        for (const auto& place : places(e, state)) {
            if (reborrow_holders && e.type.reference()) {
                Access holder = place;
                holder.mut = true;
                holder.held_limit = reborrow_holders->held_limit;
                access(holder, true, state, reborrow_holders->span, reborrow_holders->site);
                reborrow_holders->places.push_back(std::move(holder));
            } else {
                access(place, false, state, e.span);
            }
        }
        if (!e.link_name.empty()) {
            // HX1.4 (H4.3): a module-level value is never copied out unless Copy (a
            // `let p = STATIC;` duplicated a noncopyable static and dropped the copy).
            if (!inspect && !e.type.copyable()) {
                source.fail("E0205",
                            "a noncopyable static cannot be copied or moved out; borrow it "
                            "with `&`",
                            e.span);
            }
            return unknown(e.type);
        }
        if (e.symbol < 0 && e.type.integer()) {
            return unknown(e.type);
        }
        const auto* found = state.local(e.symbol);
        if (!found) {
            throw std::logic_error("internal error: missing local in borrow checking");
        }
        require_ready(*found, e.span);
        // R3d.6 facts hook (D282): a holder read keeps its loans live.
        if (borrow_facts_sink()) {
            for (const auto& reference : found->value.references.check()) {
                for (const int id : reference.permits) {
                    const auto& loan = loans.at(static_cast<size_t>(id));
                    record_loan_use(source, loan.span, loan.mut, e.span);
                }
            }
        }
        if (!inspect && !e.type.copyable()) {
            constexpr auto message = "an existing noncopyable value requires explicit move";
            reject_discard(e, *found, message);
            suggest_argument_move(e, state, message);
            source.fail("E0205", message, e.span);
        }
        if (!inspect && generic_results.tracks(e.type) && !found->pending_results.empty()) {
            state.local_mut(e.symbol).pending_results.clear();
            found = state.local(e.symbol);
        }
        return found->value;
    }
    case Expr::Borrow: {
        Value value;
        const bool mut = e.type.form == Type::MutableReference;
        if (const Expr* pointer = raw_deref_pointer(*e.args[0])) {
            // H2.2c (D662): `&*p` / `&(*p).f` (unsafe) has no loan path of its own: the
            // reference borrows the pointer's place instead (scoped like `&p`, D660), so
            // it never outlives the pointer and the pointer is not reassigned meanwhile.
            // RF1.j (F-017): the pointer place is read once, so `&(*self.ptr).f` (the
            // receiver of `(*self.ptr).f.m()`) does not read `self` after its last use.
            const auto pointer_places = places(*pointer, state);
            for (const Expr* at = e.args[0].get(); at->kind != Expr::Dereference;
                 at = at->args[0].get()) {
                if (at->kind == Expr::Index) {
                    expression(*at->args[1], state);
                }
            }
            if (state.reachable()) {
                // A shared loan on the pointer, even for `&mut *p`: the pointee's
                // exclusivity is the unsafe block's contract, not the pointer binding's.
                // CX-688: the loan anchors the pointee place a deref through the
                // reference reaches (referent_path), exclusive for `&mut *p`.
                for (const auto& place : pointer_places) {
                    const auto reference = borrow(e, place, false, state);
                    auto& loan = loans.at(static_cast<size_t>(reference.loan));
                    loan.anchor = true;
                    loan.anchor_mut = mut;
                    value.references.add(reference);
                }
            }
            return value;
        }
        deref_carried.clear();
        auto paths = places(*e.args[0], state);
        value = borrow_places(e, e.args[0]->type, paths, mut, state);
        deref_carried.clear();
        return value;
    }
    case Expr::RawAddress:
        // Spec 15 Raw memory rule 2 / D579: the place's move state is checked (moved or
        // partly moved -> E0201 / E0203 / E0206), but no loan is made and no live loan is
        // consulted, so `&raw` works under a live `&mut`. The pointer carries no reference.
        places(*e.args[0], state);
        return {};
    case Expr::Move: {
        const auto& operand = *e.args[0];
        const bool projected =
            generic_results.tracks(e.type) && operand.is_place &&
            (operand.kind == Expr::Dereference || operand.kind == Expr::Member);
        consume_next = projected;
        auto value = expression(operand, state, true);
        consume_next = false;
        if (generic_results.tracks(e.type) && !projected) {
            consume(places(operand, state), state);
        }
        if (!e.type.copyable()) {
            if (e.args[0]->kind == Expr::Member) {
                move_field(e, value, state);
                return value;
            }
            if (e.args[0]->kind == Expr::Index) {
                // DF.1a (D-DF8): an element is borrowed or replaced, never moved out.
                source.fail("E0206",
                            "cannot move out of an array or view element; borrow it "
                            "(`&a[i]`) or take it with `memory::replace(&mut a[i], v)` "
                            "(`view.swap(i, j)` exchanges two elements)",
                            e.span);
            }
            if (e.args[0]->kind == Expr::Name && !e.args[0]->link_name.empty()) {
                source.fail("E0205", "a static is never moved out; borrow it with `&`", e.span);
            }
            if (e.args[0]->kind != Expr::Name) {
                source.fail("E0901", "partial moves of noncopyable places are not implemented",
                            e.span);
            }
            int id = e.args[0]->symbol;
            // DF.3b slice 6: a move conflicts with every live loan on the place, whatever
            // its type. Gating on `needs_cleanup()` let a generic body move a borrowed `T`
            // (T may be a drop type) and a ref struct carry `&mut` loans past the move.
            for (const auto& place : places(*e.args[0], state)) {
                access(place, true, state, e.span);
            }
            state.local_mut(id).status = Local::Moved;
            state.local_mut(id).move_site = {e.span, e.inferred_capture};
            record_move(source, e.span, e.args[0]->span); // R3d.5 facts hook (D260)
            state.local_mut(id).value.references.clear();
            value.moves.insert(id);
        }
        return value;
    }
    case Expr::Index:
        if (!inspect && !e.type.copyable()) {
            source.fail("E0205",
                        "a noncopyable array or view element cannot be copied out; borrow "
                        "it (`&a[i]`) or take it with `memory::replace(&mut a[i], v)`",
                        e.span);
        }
        if (!e.type.contains_borrow()) {
            for (const auto& place : places(e, state)) {
                access(place, false, state, e.span);
            }
            return unknown(e.type);
        }
        if (!e.is_place) {
            // PF1.b (D1036): an element of an array value holds all of the array's loans.
            auto base = expression(*e.args[0], state);
            if (state.reachable()) {
                expression(*e.args[1], state);
            }
            return projection(base, {}, e.type);
        }
        // PF1.b: an element place reads like a field: the array's loans (transparent).
        [[fallthrough]];
    case Expr::Dereference:
    case Expr::Member:
        if (!inspect && !e.type.copyable()) {
            constexpr auto message =
                "noncopyable field requires explicit `move` (`move x.field`), borrow "
                "(`&x.field`), or struct destructuring";
            suggest_argument_move(e, state, message);
            if (!e.is_place) {
                diagnostic_rules::fail(
                    source, diagnostic_rules::temporary_field, e.span, message, "consume-field",
                    "The checker needs a named owner to track the move. Bind the "
                    "record first, then explicitly move the field from that binding.",
                    {}, {{"expression", e.args[0]->span, "this field has no stable owner"}});
            }
            source.fail("E0205", message, e.span);
        }
        if (e.is_place) {
            // Consumed (a copy, or the operand of `move`): its obligations go with the value.
            // Evaluated once: a second walk would see a pruned reference (R4a.7).
            const bool take = std::exchange(consume_next, false) || !inspect;
            deref_carried.clear();
            const auto accessed = places(e, state);
            if (take && e.type.contains_obligation() && accessed.size() > 1) {
                // Which referent the copy came from is unknown, so no obligation can be
                // cleared: the same rule as `discharge` (D148).
                for (const auto& place : accessed) {
                    const auto* local = local_find(state, place.path);
                    if (local &&
                        !project_results(local->pending_results, place.path.fields).empty()) {
                        lost_result(e.span, "read-result");
                    }
                }
            }
            std::optional<Value> result;
            for (const auto& place : accessed) {
                if (reborrow_holders) {
                    Access holder = place;
                    holder.mut = true;
                    holder.held_limit = reborrow_holders->held_limit;
                    access(holder, true, state, reborrow_holders->span, reborrow_holders->site);
                    reborrow_holders->places.push_back(std::move(holder));
                } else {
                    access(place, false, state, e.span);
                }
                if (generic_results.tracks(e.type) || e.type.contains_borrow()) {
                    // A copy out of a reference parameter's referent starts fresh
                    // obligations; the referent's stay with the caller (D148).
                    // R4b b6: a borrowed field of a ref struct local copies its loans.
                    // D1031: a fresh arena place is no local's storage.
                    const bool fresh = recorded_carried(place.path.root, place.path.fields) ||
                                       std::any_of(place.path.fields.begin(),
                                                   place.path.fields.end(), fresh_field);
                    const auto* local = fresh ? nullptr : local_find(state, place.path);
                    // R4b b7: through a `&R` parameter, the field's carried loans (D745).
                    std::optional<std::vector<Reference>> carried;
                    if (e.type.contains_borrow() && !local) {
                        if (static_text_root(place.path.root)) {
                            std::vector<std::pair<Projection, Type::Form>> paths;
                            borrow_paths(e.type, {}, paths);
                            const Access text{
                                {global_root(static_text_name), {}}, {}, false, true};
                            std::vector<Reference> static_refs;
                            for (const auto& [at, kind] : paths) {
                                if (kind == Type::MutableReference) {
                                    continue;
                                }
                                auto r = borrow(e, text, false, state);
                                r.at = at;
                                static_refs.push_back(std::move(r));
                            }
                            carried = std::move(static_refs);
                        } else {
                            carried = carried_references(state, place.path, {}, e.type);
                        }
                    }
                    if (e.type.contains_borrow() && !carried &&
                        (!local || obligation_prefix(place.path.fields) != place.path.fields)) {
                        diagnostic_rules::fail(
                            source, diagnostic_rules::indirect_field, e.span,
                            "a borrowed field read through a reference is not supported yet",
                            "read-field",
                            "The checker cannot trace the field's loans through this "
                            "reference. Pass the borrowed field directly instead.",
                            {},
                            {{"expression", e.span,
                              "this read needs the field's inner loans"}});
                    }
                    auto projected =
                        local && obligation_prefix(place.path.fields) == place.path.fields
                            ? projection(local->value, place.path.fields, e.type)
                            : unknown(e.type);
                    if (carried) {
                        for (const auto& reference : *carried) {
                            projected.references.add(reference);
                        }
                    }
                    result =
                        result ? unite(std::move(*result), projected) : std::move(projected);
                }
            }
            if (result) {
                if (take && generic_results.tracks(e.type)) {
                    consume(accessed, state);
                }
                return std::move(*result);
            }
        } else {
            auto base = expression(*e.args[0], state);
            if (e.kind != Expr::Member) {
                return unknown(e.type);
            }
            const Projection prefix{e.field_indices[0]};
            expand_toward(base.results, prefix, false);
            for (const auto& path : base.results) {
                if (!within(path, prefix) && result_position(e.args[0]->type, path)) {
                    source.fail(
                        "E0301",
                        "field selection would discard an unhandled result in another field",
                        e.span);
                }
            }
            for (const auto& path : base.results) {
                if (!within(path, prefix) && abandon_path(e.args[0]->type, path)) {
                    std::string what = "field selection would drop a linear value in another "
                                       "field or the value itself";
                    what += linear_consume_hint(program, e.args[0]->type);
                    diagnostic_rules::fail(
                        source, diagnostic_rules::linear_projection, e.span, std::move(what),
                        "select-field", "Bind the aggregate and consume all its linear values.",
                        {},
                        {{"expression", e.args[0]->span,
                          "this aggregate contains a linear value"}});
                }
            }
            return projection(base, prefix, e.type);
        }
        return unknown(e.type);
    case Expr::Length:
        for (const auto& place : places(*e.args[0], state)) {
            access(place, false, state, e.span);
        }
        return unknown(e.type);
    case Expr::ArrayLiteral: {
        // PF1.b (D1036): an array of borrowed elements holds the join of their loans.
        Value joined = unknown(e.type);
        bool first = true;
        for (const auto& element : e.args) {
            auto item = expression(*element, state);
            if (!state.reachable()) {
                break;
            }
            if (e.type.contains_borrow()) {
                joined = first ? std::move(item) : unite(std::move(joined), item);
                first = false;
            }
        }
        return joined;
    }
    case Expr::Subslice:
        return subslice(e, state);
    case Expr::ArrayRepeat:
        // The element is evaluated once (even for count 0) and copied; the count is constant.
        // PF1.b: every copy holds the element's loans.
        if (auto item = expression(*e.args[0], state); e.type.contains_borrow()) {
            return item;
        }
        return unknown(e.type);
    case Expr::Null: {
        Value value;
        value.terminal = false;
        value.absences.insert(0);
        set_tags(value, {}, {0});
        return value;
    }
    case Expr::Present: {
        auto payload = expression(*e.args[0], state);
        auto result = unknown(e.type);
        result.results.clear();
        embed(result, {optional_payload}, payload);
        result.moves = std::move(payload.moves);
        set_tags(result, {}, {1});
        refresh_presence(result, e.type);
        return result;
    }
    case Expr::OptionalTest:
        expression(*e.args[0], state, true);
        return unknown(e.type);
    case Expr::Call: {
        struct CallScope {
            const Expr*& active;
            const Expr* previous;
            ~CallScope() {
                active = previous;
            }
        } call_scope{current_call, std::exchange(current_call, &e)};
        Value result = unknown(e.type);
        bool capture = registering_defer && registering_defer->expr.get() == &e;
        const auto effect =
            receiver_views && !capture ? receiver_views->task_effect(e) : TaskEffect::None;
        const int receiver = effect == TaskEffect::None ? -1 : borrowed_local(*e.args[0]);
        int spawned_task = -1;
        const auto rv = resolve_call_receiver_view(program, receiver_views, current_unit, e);
        const ReceiverView* arg0_view = rv.view;
        // F4: a `&mut` result `from self` may lie behind any field the view reads, not only
        // its exclusive ones: `&mut *self.ptr.add(i)` reads `ptr` shared. Its view loans are
        // all exclusive, or the result would hold no `&mut` loan at all.
        const bool view_all_exclusive =
            arg0_view && e.borrow_source == 0 && e.type.contains_mutable_borrow();
        std::vector<Value> arguments;
        std::optional<Value> spawned; // R8.3: a `Scope.start` closure argument
        LoanSet scoped_receiver_refs;
        Value returned_input;
        LoanSet more_input_refs;
        LoanSet fresh_carried;
        std::unordered_map<int, size_t> loan_param_index;
        auto record_input_loans = [&](size_t param_index, const LoanSet& refs) {
            for (const auto& ref : refs) {
                const auto [it, added] = loan_param_index.try_emplace(ref.loan, param_index);
                if (!added && it->second != param_index) {
                    it->second = SIZE_MAX;
                }
            }
        };
        bool more_absences = false;
        bool more_can_be_empty = true;
        // `&mut` arguments into result-bearing storage, reinstated once the call runs (D149).
        std::vector<std::pair<Path, const Type*>> replaced;
        Span deferred_result_argument{};
        // SA.12 (D-C314): a `T from d` store-plan result of a borrow-carrying T (the old
        // value of `*d`, as D775's `replace`); per argument its stored / dest loans.
        const bool store_borrows = e.store_result && e.type.contains_borrow();
        std::vector<LoanSet> store_sources, store_dests;
        if (e.store_into) {
            store_sources.resize(e.args.size());
            store_dests.resize(e.args.size());
        }
        // D1123 (two-phase reborrow): a `&mut` local or field reborrow argument is reserved
        // while the later arguments run (a shared loan on its places: reads pass, writes and
        // `&mut` borrows of them are E0202) and activated before the call (its exclusive loan
        // checked against everything live then, the later arguments' loans included). Held
        // entries: [start, own) the argument's own temporaries, [own, end) the reservation.
        struct Reserved {
            size_t start, own, end;
            Value reborrow;
            std::vector<Access> places;
            Span span;
            const Expr* site;
        };
        std::vector<Reserved> reserved;
        for (size_t step = 0; step < e.args.size(); ++step) {
            // c7 slice 4: `operands_first` evaluates the arguments after the first, then the
            // first.
            const size_t argument_index =
                e.operands_first && e.args.size() > 1 ? (step + 1) % e.args.size() : step;
            const auto& arg = e.args[argument_index];
            size_t argument_start = state.held().size();
            int source_local = -1;
            Value argument;
            // R4b b6 fix: a `&mut` field of a local ref struct (`g(c.p)`) is reborrowed like a
            // `&mut` local, not moved out (a partial move).
            const Expr* reborrow_root = nullptr;
            bool through_deref = false;
            if (arg->type.form == Type::MutableReference &&
                !(arg->type.interface_reference() && arg->type.element->fn_interface_once())) {
                if (arg->kind == Expr::Name) {
                    reborrow_root = arg.get();
                } else if (arg->kind == Expr::Dereference && arg->is_place &&
                           arg->type.interface_reference() &&
                           arg->args[0]->kind == Expr::Name) {
                    // R9: `*r` of `r: &mut &mut I` (a receiver through an `if let` binding
                    // of an optional interface reference) reborrows like `r` itself.
                    if (arg->args[0]->link_name.empty()) {
                        reborrow_root = arg->args[0].get();
                    }
                } else if (arg->kind == Expr::Member && arg->is_place) {
                    const Expr* base = arg.get();
                    while ((base->kind == Expr::Member && base->is_place) ||
                           (base->kind == Expr::Dereference && base->is_place &&
                            base->mutable_place &&
                            (base->args[0]->type.form == Type::MutableReference ||
                             base->args[0]->type.form == Type::Owner))) {
                        if (base->kind == Expr::Dereference) {
                            through_deref = true;
                        }
                        base = base->args[0].get();
                    }
                    if (base->kind == Expr::Name && base->link_name.empty()) {
                        reborrow_root = base;
                    }
                }
            }
            auto reserve_receiver = [&](const std::vector<Access>& base_paths, bool two_phase,
                                        const std::vector<Access>& extra_places = {}) {
                static const std::vector<ReceiverViewEntry> whole_view{
                    ReceiverViewEntry{{}, {}, true, {}}};
                const auto& entries =
                    (argument_index == 0 && arg0_view) ? arg0_view->entries : whole_view;
                const size_t own_end = state.held().size();
                std::vector<Access> reserve_places;
                Value reservation;
                for (const auto& base_place : base_paths) {
                    for (const auto& entry : entries) {
                        Access fp = base_place;
                        fp.path.fields.insert(fp.path.fields.end(), entry.field_indices.begin(),
                                              entry.field_indices.end());
                        fp.mut = entry.exclusive || view_all_exclusive ||
                                 !(argument_index == 0 && arg0_view);
                        const auto taken = borrow(*arg, fp, fp.mut, state);
                        argument.references.add(taken);
                        if (two_phase && fp.mut) {
                            reservation.references.add(borrow(*arg, fp, false, state, false));
                            fp.held_limit = argument_start;
                            reserve_places.push_back(std::move(fp));
                        } else if (two_phase) {
                            // F4 verifier: a field the callee only reads stays shared
                            // borrowed while the later arguments run (no `&mut` / move).
                            reservation.references.add(taken);
                        }
                    }
                }
                if (two_phase) {
                    for (auto place : extra_places) {
                        place.held_limit = argument_start;
                        reserve_places.push_back(std::move(place));
                    }
                }
                if (!reserve_places.empty()) {
                    retain(state, reservation);
                    reserved.push_back({argument_start, own_end, state.held().size(), argument,
                                        std::move(reserve_places), arg->span, arg.get()});
                } else {
                    retain(state, argument);
                }
            };
            if (reborrow_root && through_deref) {
                // D2.6 (L-OWN.3): canonicalize an implicit `&mut` place reborrow through
                // `&mut` / `own` dereference (`self.conn`, `s.conn.bump()`) to `&mut *place`,
                // evaluating the base once while keeping `arg->span` and receiver sites.
                const bool two_phase = argument_index + 1 < e.args.size() &&
                                       !e.operands_first && !capture && !e.store_into &&
                                       !e.scoped_spawn && arg->type.element &&
                                       !arg->type.element->contains_borrow() &&
                                       !arg->type.element->contains_result();
                ReborrowHolders holders{{}, argument_start, arg->span, arg.get()};
                struct HolderScope {
                    ReborrowHolders*& active;
                    ReborrowHolders* previous;
                    ~HolderScope() {
                        active = previous;
                    }
                } holder_scope{reborrow_holders, std::exchange(reborrow_holders, &holders)};
                deref_carried.clear();
                const auto base_paths =
                    deref_places(*arg, *arg->type.element, arg->span, state);
                if (!state.reachable()) {
                    return result;
                }
                if ((argument_index == 0 && arg0_view) || two_phase) {
                    reserve_receiver(base_paths, two_phase, holders.places);
                } else {
                    argument = borrow_places(*arg, *arg->type.element, base_paths, true, state);
                    retain(state, argument);
                }
                if (!two_phase && step + 1 < e.args.size()) {
                    for (auto place : holders.places) {
                        place.held_limit = argument_start;
                        state.hold({borrow(*arg, place, true, state, false), place.certain});
                    }
                }
                deref_carried.clear();
            } else if (reborrow_root) {
                auto value = expression(*arg, state, true);
                const bool two_phase = argument_index + 1 < e.args.size() &&
                                       !e.operands_first && !capture && !e.store_into &&
                                       !e.scoped_spawn && arg->kind != Expr::Dereference;
                const size_t own_end = state.held().size();
                // Review 1 (D1123): the reborrowed reference's own path (`f`, `c.p`) is
                // accessed exclusively too: a loan of the reference or of the ref struct
                // holding it (`&c`, `getn(&c)`) reads through it, so it conflicts with the
                // `&mut` both before the reborrow and, for a reservation, at activation.
                std::optional<Access> holder;
                if (arg->kind != Expr::Dereference) {
                    std::vector<const Expr*> chain;
                    for (const Expr* at = arg.get(); at->kind == Expr::Member;
                         at = at->args[0].get()) {
                        chain.push_back(at);
                    }
                    Path path{local_root(reborrow_root->symbol), {}};
                    for (auto at = chain.rbegin(); at != chain.rend() && !(*at)->union_member;
                         ++at) {
                        path.fields.push_back((*at)->field_indices[0]);
                    }
                    holder = Access{std::move(path), {}, true, true};
                    holder->held_limit = argument_start;
                    access(*holder, true, state, arg->span, arg.get());
                }
                std::vector<Access> places;
                Value reservation;
                Value reborrow;
                const LoanSet value_refs = value.references.def();
                for (const auto& reference : value_refs) {
                    if (!reference.at.empty() && reference.at[0] == carried_loans) {
                        // D1031: the referent's loans ride on the reborrow unchanged.
                        reborrow.references.add(reference);
                        continue;
                    }
                    const auto& loan = loans.at(static_cast<size_t>(reference.loan));
                    if (argument_index == 0 && arg0_view) {
                        const Path base_path = referent_path(loan, reference.loan);
                        const bool base_mut = referent_mut(loan);
                        for (const auto& entry : arg0_view->entries) {
                            const bool exclusive = entry.exclusive || view_all_exclusive;
                            Access place{base_path, reference.permits, exclusive && base_mut,
                                         value_refs.size() == 1};
                            place.path.fields.insert(place.path.fields.end(),
                                                     entry.field_indices.begin(),
                                                     entry.field_indices.end());
                            add_parent(place, reference.loan);
                            place.ignore_local = reborrow_root->symbol;
                            place.held_limit = argument_start;
                            const auto taken = borrow(*arg, place, exclusive, state);
                            reborrow.references.add(taken);
                            if (two_phase && exclusive) {
                                reservation.references.add(
                                    borrow(*arg, place, false, state, false));
                                places.push_back(std::move(place));
                            } else if (two_phase) {
                                // F4 verifier: a field the callee only reads stays shared
                                // borrowed while the later arguments run (no `&mut` / move).
                                reservation.references.add(taken);
                            }
                        }
                        continue;
                    }
                    // CX-688: `let s = &mut *p; f(s)` reborrows the anchor's pointee.
                    Access place{referent_path(loan, reference.loan), reference.permits,
                                 referent_mut(loan), value_refs.size() == 1};
                    add_parent(place, reference.loan);
                    place.ignore_local = reborrow_root->symbol;
                    place.held_limit = argument_start;
                    reborrow.references.add(borrow(*arg, place, true, state));
                    if (two_phase) {
                        reservation.references.add(borrow(*arg, place, false, state, false));
                        places.push_back(std::move(place));
                    }
                }
                if (two_phase && !places.empty()) {
                    retain(state, reservation);
                    if (holder) {
                        places.push_back(std::move(*holder));
                    }
                    reserved.push_back({argument_start, own_end, state.held().size(), reborrow,
                                        std::move(places), arg->span, arg.get()});
                } else {
                    retain(state, reborrow);
                }
                argument = std::move(reborrow);
                source_local = reborrow_root->symbol;
            } else if (argument_index == 0 && arg->kind == Expr::Borrow && !arg->args.empty() &&
                       arg->args[0] && !raw_deref_pointer(*arg->args[0]) &&
                       (arg0_view || (arg->type.form == Type::MutableReference &&
                                      autoref_two_phase(e, *arg, capture)))) {
                // F4 review: an autoref `&mut p` receiver (`p.at(p.count - 1)`,
                // `p.bump(p.count)`) is reserved while the later arguments run and activated
                // at the call, as a `&mut` local reborrow is (D1123).
                const bool two_phase = arg->type.form == Type::MutableReference &&
                                       autoref_two_phase(e, *arg, capture);
                deref_carried.clear();
                const auto base_paths = places(*arg->args[0], state);
                reserve_receiver(base_paths, two_phase);
                deref_carried.clear();
            } else if (argument_index == 0 && arg0_view &&
                       arg->type.form == Type::SharedReference) {
                auto value = expression(*arg, state, true);
                Value narrowed = unknown(arg->type);
                const LoanSet value_refs = value.references.def();
                const int ignore_sym =
                    (arg->kind == Expr::Name && arg->link_name.empty()) ? arg->symbol : -1;
                for (const auto& reference : value_refs) {
                    if (!reference.at.empty() && reference.at[0] == carried_loans) {
                        narrowed.references.add(reference);
                        continue;
                    }
                    const auto& loan = loans.at(static_cast<size_t>(reference.loan));
                    const Path base_path = referent_path(loan, reference.loan);
                    for (const auto& entry : arg0_view->entries) {
                        Access place{base_path, reference.permits, false,
                                     value_refs.size() == 1};
                        place.path.fields.insert(place.path.fields.end(),
                                                 entry.field_indices.begin(),
                                                 entry.field_indices.end());
                        add_parent(place, reference.loan);
                        place.ignore_local = ignore_sym;
                        place.held_limit = argument_start;
                        narrowed.references.add(borrow(*arg, place, false, state));
                    }
                }
                retain(state, narrowed);
                argument = std::move(narrowed);
                source_local = ignore_sym;
            } else if (arg->type.interface_reference() &&
                       arg->type.element->fn_interface_once() && arg->kind == Expr::Name &&
                       arg->link_name.empty()) {
                // L7.4: passing `&mut FnOnce` moves its single-call right into the callee.
                argument = expression(*arg, state, true);
                if (state.reachable()) {
                    const int id = arg->symbol;
                    for (const auto& place : places(*arg, state)) {
                        access(place, true, state, arg->span);
                    }
                    state.local_mut(id).status = Local::Moved;
                    state.local_mut(id).move_site = {arg->span, false};
                    record_move(source, arg->span, arg->span);
                    state.local_mut(id).value.references.clear();
                    argument.moves.insert(id);
                }
            } else {
                argument = expression(*arg, state);
            }
            if (!state.reachable()) {
                return result;
            }
            // Callees may exercise the entire declared capability. A moved parent
            // reference cannot bypass a still-live reborrow in the caller.
            for (const auto& reference : argument.references.def()) {
                const auto& loan = loans.at(static_cast<size_t>(reference.loan));
                const auto& argument_type = reference_type(arg->type, reference.at);
                if (argument_type.form == Type::MutableReference) {
                    if (auto parameter = whole_parameter(loan.path, *argument_type.element)) {
                        ReplacementCall edge{e.link_name, argument_index, *parameter,
                                             arg->span};
                        if (!cancellation && replacement_edges.insert(edge).second) {
                            function.replacement_calls.push_back(std::move(edge));
                        }
                    }
                }
                Access place{referent_path(loan, reference.loan), reference.permits,
                             referent_mut(loan), certain_reference(argument, reference)};
                add_parent(place, reference.loan);
                // Alternatives of this one argument are mutually exclusive, not
                // simultaneous loans. Earlier arguments and all other holders remain active.
                place.ignore_local = source_local;
                place.held_limit = argument_start;
                access(place, referent_mut(loan), state, arg->span);
                if (argument_type.form == Type::MutableReference && !state.pending().empty() &&
                    effect != TaskEffect::Spawn && effect != TaskEffect::Run &&
                    place.path.root.is_local() &&
                    program.is_lang_item(LangItem::LocalExecutor, *argument_type.element)) {
                    update_registrations(state, place.path.root.symbol(),
                                         Local::unknown_executor);
                }
                if (argument_type.form == Type::MutableReference &&
                    generic_results.may_store_result(*argument_type.element)) {
                    // The callee may overwrite the referent: a result still pending under it
                    // would be lost, as with a direct store through the reference (D149).
                    const auto* owner = local_find(state, place.path);
                    if (owner && owner->task_executor == Local::idle && place.certain &&
                        place.path.fields.empty() && reference.at.empty() &&
                        borrowed_local(*arg) == place.path.root.symbol()) {
                        if (effect == TaskEffect::Take && argument_index == 0) {
                            // The sealed method returns the old output, leaving null.
                            // The call result carries its own ordinary obligation.
                            auto& slot = state.local_mut(place.path.root.symbol());
                            slot.pending_results.clear();
                            slot.value.results.clear();
                            continue;
                        }
                        if (effect == TaskEffect::Spawn && argument_index == 1 &&
                            receiver >= 0) {
                            spawned_task = place.path.root.symbol();
                        }
                    }
                    if (owner) {
                        const auto pending = project_results(
                            owner->pending_results, obligation_prefix(place.path.fields));
                        if (any_result(*argument_type.element, pending)) {
                            source.fail(
                                "E0301",
                                "a result may be overwritten by the callee before it is "
                                "handled or discarded",
                                arg->span);
                        }
                        abandon_paths(*argument_type.element, pending);
                    }
                    if (capture && !argument_type.element->contains_result()) {
                        generic_results.abandon(*argument_type.element);
                        continue;
                    }
                    if (capture && replaced.empty()) {
                        deferred_result_argument = arg->span;
                    }
                    replaced.emplace_back(place.path, argument_type.element.get());
                }
            }
            result.moves.insert(argument.moves.begin(), argument.moves.end());
            if (e.borrow_source == argument_index) {
                returned_input = argument;
            }
            if (e.store_into) {
                for (const auto& entry : *e.store_into) {
                    if (entry.dest == argument_index) {
                        store_dests[argument_index] = argument.references.def();
                    }
                    for (const auto& from : entry.sources) {
                        if (from.index == argument_index &&
                            e.args[entry.dest]->type.element->contains_borrow()) {
                            store_sources[argument_index].merge(
                                store_source_loans(*arg, from.kind, argument, state));
                        }
                    }
                }
            }
            // R4-14 (D949): the result also carries every further listed input's loans.
            if (e.borrow_sources_more &&
                std::find(e.borrow_sources_more->begin(), e.borrow_sources_more->end(),
                          argument_index) != e.borrow_sources_more->end()) {
                const LoanSet arg_refs = argument.references.def();
                record_input_loans(argument_index, arg_refs);
                more_input_refs.merge(arg_refs);
                more_absences = more_absences || !argument.absences.empty();
                if (argument.references.empty()) {
                    auto input = argument;
                    more_can_be_empty = more_can_be_empty && available(arg->type, input);
                }
            }
            // R8.3: S1 + the S2 hold also cover a deferred `Scope.start` (it runs at the end
            // of its block, and the closure still borrows only what outlives the join).
            // R4-5 slice 3 (D1032): the moved value's loans ride on the fresh result.
            if (e.fresh_loan && argument_index == 1) {
                fresh_carried = argument.references.def();
            }
            // D1034: `list.get(i)` carries every loan the list holds (root placement).
            if (e.carried_view && argument_index == 0) {
                for (const auto& reference : argument.references.def()) {
                    const auto loan_path = loans.at(static_cast<size_t>(reference.loan)).path;
                    // The receiver's borrow remembers what the list held when it was
                    // taken (D745); the list local itself may be pruned right after.
                    std::optional<std::vector<Reference>> held;
                    if (loans.at(static_cast<size_t>(reference.loan)).shared_record) {
                        held = shared_fields(reference, *arg->type.element);
                    } else if (auto found = borrowed_carried.find(reference.loan);
                               found != borrowed_carried.end()) {
                        held = found->second;
                    } else {
                        held = carried_references(state, loan_path, {}, *arg->type.element);
                    }
                    if (!held) {
                        lost_carried(arg->span,
                                     "the loans this list holds could not be identified; "
                                     "call `get` on a list local",
                                     "borrow-element",
                                     loans.at(static_cast<size_t>(reference.loan)).span);
                    }
                    for (const auto& inner : *held) {
                        fresh_carried.insert(inner);
                    }
                }
            }
            if (e.scoped_spawn && argument_index == 0) {
                scoped_receiver_refs = argument.references.check();
            }
            if (e.scoped_spawn && argument_index == 1) {
                bool spawn_own_scope = false;
                if (function.scope_body && !function.parameters.empty() &&
                    !scoped_receiver_refs.empty()) {
                    const size_t scope_param = function.parameters.size() - 1;
                    spawn_own_scope = true;
                    for (const auto& reference : scoped_receiver_refs) {
                        const auto direct = direct_parameter(
                            loans.at(static_cast<size_t>(reference.loan)).path);
                        if (!direct || *direct != scope_param) {
                            spawn_own_scope = false;
                            break;
                        }
                    }
                }
                scoped_spawn_scan(argument.references.check(), arg->span, spawn_own_scope);
                spawned = argument;
                spawned->moves.clear();
            }
            if (capture) {
                // sp6f2: sparse -> the escape summary's temporary flags decide; a hit replays
                // the per-reference scan (raising nothing = E9000).
                const bool scan = region_checks && (!h_side() || [&] {
                                      const auto summary = escape_of(argument.references);
                                      return summary.temp_resource || summary.temp_root;
                                  }());
                if (scan && h_side()) {
                    defer_scan(argument.references.check(), arg->span);
                    throw std::logic_error(
                        "internal error: the replay of a defer check raised nothing");
                }
                defer_scan(scan ? argument.references.check() : no_loans(), arg->span);
                argument.moves.clear();
                arguments.push_back(std::move(argument));
            }
        }
        // D1123: activate the reserved reborrows, the last first (each held range stays put).
        for (auto at = reserved.rbegin(); at != reserved.rend(); ++at) {
            const auto& held = state.held();
            std::vector<Held> own(held.begin() + static_cast<ptrdiff_t>(at->start),
                                  held.begin() + static_cast<ptrdiff_t>(at->own));
            std::vector<Held> tail(held.begin() + static_cast<ptrdiff_t>(at->end), held.end());
            state.truncate_held(at->start);
            state.append_held(tail.begin(), tail.end());
            for (auto& place : at->places) { // the referents, then the holder path
                place.held_limit.reset();
                access(place, true, state, at->span, at->site);
            }
            state.truncate_held(at->start);
            state.append_held(std::make_move_iterator(own.begin()),
                              std::make_move_iterator(own.end()));
            retain(state, at->reborrow);
            state.append_held(std::make_move_iterator(tail.begin()),
                              std::make_move_iterator(tail.end()));
        }
        // R8.3 (S2): the closure's loans stay live until the scope body ends (the scope
        // joins after it), held like a deferred call's arguments at the body's outermost
        // scope; a later conflicting use of the place in the body is a borrow error.
        if (spawned && !spawned->references.empty()) {
            auto& site = spawn_sites[&e];
            if (!site) {
                site = make_stmt();
            }
            Value held = std::move(*spawned);
            // One hold per call site (a loop re-runs it): unite with the earlier one.
            for (const auto& action : state.deferred()) {
                if (action.site == site.get() && !action.arguments.empty()) {
                    held = unite(std::move(held), action.arguments[0]);
                }
            }
            state.drop_deferred_if(
                [&](const Deferred& action) { return action.site == site.get(); });
            note_holder(held.references, RefRegions::kDeferred, NoteSite::defer);
            std::vector<Value> holding;
            holding.push_back(std::move(held));
            state.defer({site.get(), 0, std::move(holding)});
        }
        if (capture) {
            if (!replaced.empty()) {
                // It would store a result at scope exit, where nothing can handle it.
                diagnostic_rules::fail(
                    source, diagnostic_rules::deferred_result, e.span,
                    "a deferred call cannot take '&mut' to result-bearing storage",
                    "defer-call",
                    "A result written at scope exit cannot be checked. Call the function "
                    "now and handle the new result before leaving the block.",
                    {},
                    {{"expression", deferred_result_argument,
                      "this mutable argument may receive a result"}});
            }
            for (const auto& argument : arguments) {
                note_holder(argument.references, RefRegions::kDeferred, NoteSite::defer);
            }
            state.defer({registering_defer, scope, std::move(arguments)});
        } else {
            for (const auto& [path, referent] : replaced) {
                reinstate(path, *referent, state);
            }
            if (spawned_task >= 0) {
                // A failed spawn on an idle slot leaves it idle. Either way
                // no other executor can subsequently publish an output.
                state.local_mut(spawned_task).task_executor = receiver;
            } else if (effect == TaskEffect::Run && receiver >= 0) {
                update_registrations(state, receiver, Local::idle);
            }
        }
        // Position-independent: a deferred replace is checked at registration too, since
        // the scope-exit run checks nothing (a loan on a scope local would dangle).
        LoanSet result_stored;
        if (e.store_into) {
            result_stored = store_call(e, store_sources, store_dests, state);
        }
        // A generic `from` contract (including a carried Self.Item) may instantiate to a
        // plain value. Only a result with borrow paths needs loans from the argument.
        if (e.borrow_source && !capture && e.type.contains_borrow()) {
            if (!returned_origins.contains(&e) &&
                returned_origins.size() >= split_origin_span - 1) { // carried_use_origin
                source.fail("E0002", "a function exceeds 2^61 returned-borrow origins", e.span);
            }
            auto [origin, inserted] = returned_origins.try_emplace(&e, returned_origins.size());
            (void)inserted;
            const size_t projection = returned_projection - origin->second;
            // DF.3c slice 4 (K16c): a `from p.field` result through a reference on an
            // exclusive loan of the field takes a split origin (disjoint per call).
            const bool split_call =
                (!e.borrow_field.empty() || e.borrow_carried || store_borrows) &&
                !e.fresh_loan && e.args[*e.borrow_source]->type.reference();
            std::vector<std::pair<Projection, Type::Form>> paths;
            borrow_paths(e.type, {}, paths);
            LoanSet returned_input_refs;
            // D770: a carried `Self.X` result is a `from self.field` with an empty field path.
            const bool from_field =
                !e.borrow_field.empty() || e.borrow_carried || store_borrows;
            bool field_complete = false;
            if (from_field) {
                returned_input_refs =
                    field_references(e, returned_input, state, field_complete);
            } else {
                returned_input_refs = returned_input.references.def();
            }
            // The callee may return the value it just stored (`return *d`, safe code), so a
            // `T from d` result also holds the loans stored into `*d`, not only the old ones.
            if (store_borrows) {
                returned_input_refs.merge(result_stored);
            }
            record_input_loans(*e.borrow_source, returned_input_refs);
            returned_input_refs.merge(more_input_refs);
            std::optional<DefaultUnionOrigin> default_union_info;
            if (e.borrow_sources_more && !e.borrow_sources_more->empty() && receiver_views) {
                const auto [callee_unit, callee] = receiver_views->callee(e);
                if (callee && callee->borrow_from.empty() && callee->result.contains_borrow() &&
                    !callee->closure && callee->borrow_sources_more &&
                    !callee->borrow_sources_more->empty()) {
                    DefaultUnionOrigin info;
                    info.callee_name = callee->name;
                    info.callee_unit = callee_unit;
                    info.callee_span = callee->span;
                    for (size_t i = 0; i < callee->parameters.size(); ++i) {
                        if (i == *callee->borrow_source ||
                            std::find(callee->borrow_sources_more->begin(),
                                      callee->borrow_sources_more->end(),
                                      i) != callee->borrow_sources_more->end()) {
                            if (valid_identifier(callee->parameters[i].name)) {
                                info.borrowed_params.push_back(callee->parameters[i].name);
                            }
                        }
                    }
                    if (info.borrowed_params.size() >= 2) {
                        default_union_info = std::move(info);
                    }
                }
            }
            // Fn(T, .., T): T can consume whole opaque values (e.g. an
            // iterator reduction). A non-Copy ref parameter has one loan
            // position. Keep every moved loan there, including its split
            // origin, without nesting another reborrow on each iteration.
            // A concrete reference also has only that position. A concrete
            // aggregate may rearrange its fields and needs the full mapping.
            const bool moved_inputs =
                e.moves_opaque_inputs && (e.type.borrow_parameter() || e.type.reference());
            for (const auto& reference : returned_input_refs) {
                if (moved_inputs) {
                    result.references.add(reference);
                    continue;
                }
                // Copy the loan before borrow() can grow and reallocate the loan table.
                const auto loan = loans.at(static_cast<size_t>(reference.loan));
                Access place{referent_path(loan, reference.loan), reference.permits,
                             referent_mut(loan),
                             returned_input_refs.size() == 1 &&
                                 returned_input.absences.empty() && !more_absences};
                add_parent(place, reference.loan);
                const size_t at_origin = split_call && referent_mut(loan)
                                             ? split_projection - origin->second
                                             : projection;
                if (std::find(place.path.fields.begin(), place.path.fields.end(), at_origin) !=
                    place.path.fields.end()) {
                    lost_loop_origin(e.span, loan.span, true);
                }
                const size_t tail_origin =
                    e.fresh_loan ? fresh_origin + origin->second : at_origin;
                if (e.fresh_loan) {
                    place.mut = true;
                }
                // R4b b7: a `from p.field` result borrows what the field carries, not the
                // argument's own loan, so the output's conflict check ignores that loan (a
                // `&R` parameter's reborrow `self` overlaps its carried loans' paths); the
                // result's permits stay without it, so it does not keep the argument live.
                Access checked = place;
                if (from_field) {
                    for (const auto& input : returned_input.references.def()) {
                        checked.permits.merge(input.permits);
                    }
                }
                const size_t base_fields = place.path.fields.size();
                const size_t checked_base = checked.path.fields.size();
                for (const auto& [at, kind] : paths) {
                    bool exclusive = kind == Type::MutableReference;
                    if (kind == Type::MutableReference && !referent_mut(loan) &&
                        !e.fresh_loan) {
                        // Opaque ref parameters may hold only a shared view
                        // (including static text). Carry that capability as is.
                        if (!reference_type(e.type, at).borrow_parameter()) {
                            continue;
                        }
                        exclusive = false;
                    }
                    place.path.fields.resize(base_fields);
                    checked.path.fields.resize(checked_base);
                    place.path.fields.push_back(tail_origin);
                    checked.path.fields.push_back(tail_origin);
                    if (!e.fresh_loan && !at.empty()) {
                        place.path.fields.insert(place.path.fields.end(), at.begin(), at.end());
                        checked.path.fields.insert(checked.path.fields.end(), at.begin(),
                                                   at.end());
                    }
                    if (from_field) {
                        if (split_call && !store_borrows && kind == Type::MutableReference &&
                            referent_mut(loan)) {
                            if (const auto site_it = identities.find(&e);
                                site_it != identities.end()) {
                                if (const auto own = site_it->second.find({place.path, true});
                                    own != site_it->second.end()) {
                                    checked.permits.insert(own->second);
                                }
                            }
                        }
                        access(checked, exclusive, state, e.span, &e);
                    }
                    auto output = borrow(e, place, exclusive, state, !from_field);
                    output.at = at;
                    if (default_union_info) {
                        std::string source_param;
                        if (const auto src_it = loan_param_index.find(reference.loan);
                            src_it != loan_param_index.end() && src_it->second != SIZE_MAX) {
                            const auto [callee_u, callee_fn] = receiver_views->callee(e);
                            (void)callee_u;
                            if (callee_fn && src_it->second < callee_fn->parameters.size() &&
                                valid_identifier(callee_fn->parameters[src_it->second].name)) {
                                source_param = callee_fn->parameters[src_it->second].name;
                            }
                        }
                        auto [union_slot, union_inserted] =
                            default_union_loans.try_emplace(output.loan, *default_union_info);
                        if (union_inserted) {
                            union_slot->second.conflicting_param = std::move(source_param);
                        } else if (union_slot->second.conflicting_param != source_param) {
                            union_slot->second.conflicting_param.clear();
                        }
                    }
                    if (!e.fresh_loan) {
                        auto [slot, added] =
                            returned_input_of.try_emplace(output.loan, reference.loan);
                        if (!added && slot->second != reference.loan) {
                            slot->second = -1;
                        }
                    }
                    if (e.type.form == Type::SharedReference &&
                        e.type.element->form == Type::Named && e.type.element->ref_struct() &&
                        !e.type.element->contains_mutable_borrow() && !e.carried_view) {
                        loans.at(static_cast<size_t>(output.loan)).shared_record = true;
                    }
                    result.references.add(output);
                }
            }
            // R4-5 slice 3 (D1031 / D1032): a sealed create's fresh referent is no tracked
            // place, so the loans the moved value carries sit on the result at the carried
            // position {result position, carried_loans, value position..}: they stay live
            // (and escape-checked) as long as the result, and `*r` reads them back.
            if (e.fresh_loan) {
                for (const auto& [at, kind] : paths) {
                    if (kind != Type::MutableReference) {
                        continue;
                    }
                    for (auto carried : fresh_carried) {
                        Projection position = at;
                        position.push_back(carried_loans);
                        position.insert(position.end(), carried.at.begin(), carried.at.end());
                        carried.at = std::move(position);
                        result.references.add(carried);
                    }
                }
            }
            // D1034: a `get` result's referent (a list element) carries the list's loans,
            // each at every borrow position of the element (the list is opaque: which
            // element holds which loan is unknown).
            if (e.carried_view) {
                for (const auto& [at, kind] : paths) {
                    const Type& element = *reference_type(e.type, at).element;
                    std::vector<std::pair<Projection, Type::Form>> inside;
                    borrow_paths(element, {}, inside);
                    for (const auto& [below, inner_kind] : inside) {
                        (void)inner_kind;
                        for (auto carried : fresh_carried) {
                            Projection position = at;
                            position.push_back(carried_loans);
                            position.insert(position.end(), below.begin(), below.end());
                            carried.at = std::move(position);
                            result.references.add(carried);
                        }
                    }
                }
            }
            // D776 also permits static text when a declared source is null or
            // an empty variant. Keep those return paths reachable, but never
            // replace a missing required loan or a loan lost in a projection.
            if (returned_input_refs.empty() && more_can_be_empty && state.reachable() &&
                (field_complete ||
                 (returned_input.references.empty() &&
                  available(e.args[*e.borrow_source]->type, returned_input)))) {
                for (const auto& [at, kind] : paths) {
                    const auto& leaf = reference_type(e.type, at);
                    // An opaque ref parameter can instantiate to a plain value
                    // or a static view. Neither supplies an exclusive loan.
                    if (!leaf.borrow_parameter() &&
                        (kind != Type::SharedReference || !static_text_result(leaf))) {
                        continue;
                    }
                    const Access text{{global_root(static_text_name), {}}, {}, false, true};
                    auto output = borrow(e, text, false, state);
                    output.at = at;
                    result.references.add(output);
                }
            }
            if (sparse_fault() == Fault::lost) {
                result.references = {}; // test hook: the result's loans are lost
            }
            const bool was_reachable = state.reachable();
            unsigned missing = 0;
            const bool exists = available(e.type, result, {}, &missing);
            // F3: a borrowed result with no loan is an impossible value, so the path ends.
            // Reached from a live local (a borrow-carrying one, or `&x`), that means its
            // loans were lost (a missed referent, a wrong prune, a receiver view too narrow
            // for the result, F4): ending the path here would silently stop checking the
            // rest of the body, so it is an internal error instead. F4 review: a variant
            // whose borrowed payload lost its loans (`Optional<&T>`'s some, a ref enum's)
            // is pruned the same way, leaving its branch unchecked. An input with no loan
            // at all (`pass(o)` of a null `o`), or a `&mut` payload with no `&mut` input
            // (`Context.from_waker(&w)`'s `hook`), is the precise case, not a loss.
            const auto input_mut = [&] {
                const auto mut_loan = [&](const Reference& reference) {
                    return referent_mut(loans.at(static_cast<size_t>(reference.loan)));
                };
                if (field_complete) {
                    // Use the selected inputs before result construction. A lost
                    // mutable result must still fail even after its loans vanish.
                    return std::any_of(returned_input_refs.begin(), returned_input_refs.end(),
                                       mut_loan);
                }
                const LoanSet input_refs = returned_input.references.def();
                return std::any_of(input_refs.begin(), input_refs.end(), mut_loan) ||
                       std::any_of(more_input_refs.begin(), more_input_refs.end(), mut_loan);
            };
            const bool lost_variant = (missing & missing_shared) != 0 ||
                                      ((missing & missing_mut) != 0 && input_mut());
            if ((!exists || lost_variant) && was_reachable &&
                (!returned_input.references.empty() || !more_input_refs.empty())) {
                // The first source can be a null literal while a later one
                // supplies a live loan. Check all listed inputs for a local.
                const Expr* root = borrow_source_local(e, *e.borrow_source);
                if (!root && e.borrow_sources_more) {
                    for (const size_t index : *e.borrow_sources_more) {
                        root = borrow_source_local(e, index);
                        if (root) {
                            break;
                        }
                    }
                }
                if (root) {
                    source.fail("E9000",
                                "internal error: borrowed result of a call through '" +
                                    root->text + "' has no loan" +
                                    (exists ? " in one of its variants" : "") + " in '" +
                                    function.name +
                                    "' (the rest of the body would go unchecked)",
                                e.span);
                }
            }
            state.set_reachable(exists);
            refresh_presence(result, e.type);
            filter_results(result);
        } else if (!e.borrow_source && !capture && !e.store_result &&
                   e.type.contains_borrow() && state.reachable()) {
            // RF1.c (D1029): a borrowed result with no borrowed input holds only static
            // data (the callee's verify_return, D776): a shared static-text loan, so a
            // bound `Slice<u8>` result is a live reference.
            std::vector<std::pair<Projection, Type::Form>> paths;
            borrow_paths(e.type, {}, paths);
            const Access text{{global_root(static_text_name), {}}, {}, false, true};
            for (const auto& [at, kind] : paths) {
                if (kind == Type::MutableReference) {
                    continue;
                }
                auto output = borrow(e, text, false, state);
                output.at = at;
                result.references.add(output);
            }
        }
        return result;
    }
    case Expr::Initializer:
    case Expr::Variant: {
        auto result = unknown(e.type);
        result.results.clear();
        for (size_t i = 0; i < e.args.size(); ++i) {
            auto value = expression(*e.args[i], state);
            result.moves.insert(value.moves.begin(), value.moves.end());
            Projection prefix;
            if (e.kind == Expr::Variant) {
                prefix.push_back(static_cast<size_t>(e.symbol));
            }
            prefix.push_back(e.field_indices[i]);
            embed(result, prefix, value);
        }
        if (e.kind == Expr::Variant) {
            set_tags(result, {}, {static_cast<size_t>(e.symbol)});
        }
        // DF.4a: a literal of a linear root type opens its own obligation (spec 9 Linear).
        if (e.type.form == Type::Result ||
            (e.type.form == Type::Named && e.type.traits && e.type.traits->linear_root)) {
            result.results.insert(Projection{});
        }
        return result;
    }
    case Expr::Binary:
        if (e.text == "??" || e.text == "&&" || e.text == "||") {
            size_t held = state.held().size();
            auto held_results = state.held_results();
            auto left = expression(*e.args[0], state);
            if (!state.reachable()) {
                return unknown(e.type);
            }
            if (e.text == "??" && !left.absences.contains(0)) {
                return projection(left, {optional_payload}, e.type);
            }
            if (e.text != "??" && e.args[0]->constant &&
                ((e.text == "&&" && !*e.args[0]->constant) ||
                 (e.text == "||" && *e.args[0]->constant))) {
                auto result = unknown(e.type);
                result.moves = std::move(left.moves);
                return result;
            }
            State right_state = state;
            right_state.truncate_held(held);
            if (e.text == "??") {
                // This branch proves absence, so the left operand holds no result payload.
                right_state.set_held_results(held_results);
            }
            std::vector<int> right_pruned;
            auto outer_log = std::exchange(prune_log, &right_pruned);
            auto right = [&] {
                struct Restore {
                    std::vector<int>*& slot;
                    std::vector<int>* saved;
                    ~Restore() {
                        slot = saved;
                    }
                } restore{prune_log, outer_log};
                return expression(*e.args[1], right_state);
            }();
            if (outer_log) { // a nested operand's drops are drops of the enclosing one too
                outer_log->insert(outer_log->end(), right_pruned.begin(), right_pruned.end());
            }
            right.moves.insert(left.moves.begin(), left.moves.end());
            if (e.text == "??") {
                auto payload = projection(left, {optional_payload}, e.type);
                if (!left.present()) {
                    state = std::move(right_state);
                    return right;
                }
                if (!left.absences.contains(0)) {
                    return payload;
                }
                if (!right_state.reachable()) {
                    return payload;
                }
                right_state.touch_all(right_pruned.begin(), right_pruned.end());
                state = unite(std::move(state), right_state);
                return unite(std::move(payload), right);
            }
            if (!right_state.reachable()) {
                if (e.args[0]->constant) {
                    state = std::move(right_state);
                }
                auto result = unknown(e.type);
                result.moves = std::move(left.moves);
                return result;
            }
            right_state.touch_all(right_pruned.begin(), right_pruned.end());
            state = unite(std::move(state), right_state);
            auto result = unknown(e.type);
            result.moves = std::move(right.moves);
            return result;
        }
        [[fallthrough]];
    default: {
        // R4d d1: `&T` -> `&I` keeps the operand's loans (the fat ref is the same borrow).
        // d4 slice 3 (D753): `own Env` -> `own Fn(..)` moves its operand in the same way.
        if (e.kind == Expr::Cast &&
            (e.type.interface_reference() || (e.type.form == Type::Owner && e.type.element &&
                                              e.type.element->form == Type::Interface))) {
            auto result = expression(*e.args[0], state);
            if (state.reachable() && e.type.form == Type::MutableReference &&
                e.type.interface_reference() && e.type.element->fn_interface_once() &&
                e.args[0]->kind == Expr::Borrow && !e.args[0]->args.empty() &&
                (e.args[0]->args[0]->kind == Expr::Name ||
                 e.args[0]->args[0]->kind == Expr::Temporary) &&
                e.args[0]->args[0]->symbol >= 0) {
                // L7.4: coercing `&mut f` to `&mut FnOnce(..)` consumes `f` statically while
                // transferring `f`'s carried loans onto the fat reference until called/dropped.
                const int id = e.args[0]->args[0]->symbol;
                if (const auto* local = state.local(id)) {
                    for (auto reference : local->value.references.check()) {
                        if (reference.at.empty() || reference.at[0] != carried_loans) {
                            reference.at.insert(reference.at.begin(), carried_loans);
                        }
                        result.references.add(reference);
                    }
                    state.local_mut(id).status = Local::Moved;
                    state.local_mut(id).move_site = {e.span, false};
                    record_move(source, e.span, e.args[0]->args[0]->span);
                    state.local_mut(id).value.references.clear();
                    result.moves.insert(id);
                }
            }
            return result;
        }
        Value result = unknown(e.type);
        // An operand-less intrinsic with a borrowed result (`reflect::type_name<T>()`,
        // `reflect_descriptor<T>()`: compiler-emitted text) can view only static data: a
        // shared static-text loan like a text literal's (D427) or RF1.c's no-input call
        // result. With no loan, a `from` call on it (`strip(type_name<T>())`) had a
        // loan-less borrowed result, so F3 pruned its `some` edge and the `if let` body
        // went unchecked (a missing `move` there reached lowering as E9000).
        // `reflect_field_annotation<T, A>(index)` / `reflect_variant_annotation<E, A>(tag)`
        // take only a plain index and also return compiler-emitted static data (an
        // annotation value such as `json::typed::Member { name: StringView }`): same loan;
        // the index operand is evaluated like any value.
        const bool static_annotation =
            e.kind == Expr::PointerMethod &&
            (e.text == "reflect_field_annotation" || e.text == "reflect_variant_annotation");
        if (e.kind == Expr::PointerMethod && (e.args.empty() || static_annotation) &&
            e.type.contains_borrow()) {
            for (const auto& arg : e.args) {
                auto value = expression(*arg, state);
                result.moves.insert(value.moves.begin(), value.moves.end());
            }
            std::vector<std::pair<Projection, Type::Form>> paths;
            borrow_paths(e.type, {}, paths);
            const Access text{{global_root(static_text_name), {}}, {}, false, true};
            for (const auto& [at, kind] : paths) {
                if (kind == Type::MutableReference) {
                    continue;
                }
                auto output = borrow(e, text, false, state);
                output.at = at;
                result.references.add(output);
            }
            return result;
        }
        // H2.2c (D574, D660): a raw view borrows its anchor (a reborrow of each of the
        // anchor's loans, like a call's `from` input), else its pointer's own place (scoped
        // like `&p`), so storing or returning it past that source is E0204.
        // H2.3b: `bytes_of[_mut](&v)` borrows its reference operand the same way (an anchor).
        // UA.5: `meta_variant_field[_mut](&e)` borrows `&E` into `&F?` / `&mut F?`.
        const bool bytes_view =
            e.kind == Expr::PointerMethod &&
            (e.text == "bytes_of" || e.text == "bytes_of_mut" ||
             e.text == "meta_variant_field" || e.text == "meta_variant_field_mut");
        if (e.kind == Expr::PointerMethod && e.text == "meta_variant_is") {
            const auto& arg = *e.args[0];
            const bool reborrow =
                arg.kind == Expr::Name && arg.type.form == Type::MutableReference;
            auto target = expression(arg, state, reborrow);
            result.moves.insert(target.moves.begin(), target.moves.end());
            return result;
        }
        if (e.kind == Expr::PointerMethod && e.text == "from_raw_parts_split") {
            // DF.3c (D772): the split anchor. The named anchor is read, not moved; the
            // owner stays borrowed (writing it while a view lives is E0202) and a view
            // never outlives the anchor's loans (E0204). Disjointness is the unsafe
            // obligation. HX1.2 (D1001): sibling-group loan. Each view takes a loan below
            // each anchor loan at a split origin of its call site, so views cut from one
            // anchor never conflict with each other (split origins are disjoint), while
            // the anchor itself (`view[0] = 1`, a place at the anchor loan) conflicts with
            // every live view for the views' whole life, not only inside the unsafe block.
            auto anchor = expression(*e.args[0], state, true);
            result.moves.insert(anchor.moves.begin(), anchor.moves.end());
            for (size_t i = 1; i < e.args.size(); ++i) {
                auto value = expression(*e.args[i], state);
                result.moves.insert(value.moves.begin(), value.moves.end());
            }
            if (!state.reachable()) {
                return result;
            }
            if (!returned_origins.contains(&e) &&
                returned_origins.size() >= split_origin_span - 1) { // carried_use_origin
                source.fail("E0002", "a function exceeds 2^61 returned-borrow origins", e.span);
            }
            const size_t origin =
                returned_origins.try_emplace(&e, returned_origins.size()).first->second;
            const LoanSet anchor_refs = anchor.references.def();
            for (const auto& reference : anchor_refs) {
                // Copy the loan before borrow() can grow and reallocate the loan table.
                const auto loan = loans.at(static_cast<size_t>(reference.loan));
                Access place{referent_path(loan, reference.loan), reference.permits,
                             referent_mut(loan), anchor_refs.size() == 1};
                add_parent(place, reference.loan);
                if (std::find(place.path.fields.begin(), place.path.fields.end(),
                              split_projection - origin) != place.path.fields.end()) {
                    lost_loop_origin(e.span, loan.span, true);
                }
                place.path.fields.push_back(split_projection - origin);
                result.references.add(borrow(e, place, referent_mut(loan), state));
            }
            return result;
        }
        if (e.kind == Expr::PointerMethod &&
            (bytes_view || e.text == "from_raw_parts" || e.text == "from_raw_parts_mut")) {
            const bool mut = e.text == "from_raw_parts_mut" || e.text == "bytes_of_mut" ||
                             e.text == "meta_variant_field_mut";
            const bool anchored = bytes_view || e.args.size() == 3;
            if (anchored) {
                // A `&mut` local anchor is reborrowed like a call argument, not moved.
                const auto& arg = *e.args[0];
                const bool reborrow =
                    arg.kind == Expr::Name && arg.type.form == Type::MutableReference;
                const size_t start = state.held().size();
                auto anchor = expression(arg, state, reborrow);
                result.moves.insert(anchor.moves.begin(), anchor.moves.end());
                const LoanSet anchor_refs = anchor.references.def();
                for (const auto& reference : anchor_refs) {
                    // Copy the loan before borrow() can grow and reallocate the loan table.
                    const auto loan = loans.at(static_cast<size_t>(reference.loan));
                    // CX-688: a view over `&mut *p` borrows the anchor's pointee.
                    Access place{referent_path(loan, reference.loan), reference.permits,
                                 referent_mut(loan), anchor_refs.size() == 1};
                    add_parent(place, reference.loan);
                    if (reborrow) {
                        place.ignore_local = arg.symbol;
                        place.held_limit = start;
                    }
                    auto out = borrow(e, place, mut && place.mut, state);
                    if (e.text == "meta_variant_field" || e.text == "meta_variant_field_mut") {
                        out.at = {optional_payload};
                    }
                    result.references.add(out);
                }
            } else {
                // places() evaluates index operands and borrow() reports a moved-from place
                // (`h.p` after `move h`) as E0201, so the operand is not also run through
                // expression(): that would evaluate `ps[idx(move h)]` twice.
                // RF1.j (D1028): a pointer-method chain borrows its root pointer place;
                // the chain's operands (`p.add(n)`'s n) are plain reads.
                const Expr* root =
                    e.args[0]->is_place ? e.args[0].get() : raw_view_pointer_root(*e.args[0]);
                for (const Expr* link = e.args[0].get(); link != root && link;
                     link = link->args.empty() ? nullptr : link->args[0].get()) {
                    for (size_t i = 1; i < link->args.size(); ++i) {
                        auto value = expression(*link->args[i], state);
                        result.moves.insert(value.moves.begin(), value.moves.end());
                    }
                }
                const auto paths = places(root ? *root : *e.args[0], state);
                if (state.reachable()) {
                    for (const auto& place : paths) {
                        result.references.add(borrow(e, place, false, state));
                    }
                }
            }
            // args[0] (anchor or pointer place) is done; the rest are plain values.
            for (size_t i = 1; i < e.args.size(); ++i) {
                auto value = expression(*e.args[i], state);
                result.moves.insert(value.moves.begin(), value.moves.end());
            }
            return result;
        }
        // D427 / D429: `view.bytes()` (a Cast from StringView to Slice<u8>) borrows the
        // view's bytes, keyed on the view's ORIGIN, never on its type. A text-literal
        // operand -> a shared loan on the static-text root: program lifetime, never written
        // (writes stay E0104 in the checker), no local root, so it outlives every scope and
        // may be returned. Any other view (a bound local, a parameter, `*r`, a temporary)
        // borrows the view's own place: scoped like `&view`, so it never escapes as static.
        // StringView to std source slice 1 (D776): a StringView carries the loans of the
        // bytes it views, so the retypes `view.bytes()` (StringView -> Slice<u8>) and
        // `StringView.from_utf8_unchecked(slice)` (Slice<u8> -> StringView) keep their
        // operand's loans: a literal's static-text loan, a param slice's caller loans.
        // D780: the view is a ref struct `{ data: Slice<u8> }` (D781), so the loans move
        // between the slice's own path and the view's field 0.
        if (e.kind == Expr::Cast && e.args.size() == 1 &&
            (e.args[0]->type.string_view() || e.type.string_view()) &&
            e.type.contains_borrow() && e.args[0]->type.contains_borrow()) {
            auto value = expression(*e.args[0], state);
            result.moves.insert(value.moves.begin(), value.moves.end());
            const bool from_view = e.args[0]->type.string_view();
            for (auto reference : value.references.def()) {
                if (from_view) {
                    if (reference.at.empty() || reference.at.front() != 0) {
                        continue;
                    }
                    reference.at.erase(reference.at.begin());
                } else {
                    reference.at.insert(reference.at.begin(), 0);
                }
                result.references.add(reference);
            }
            return result;
        }
        // DF.3c: `view.as_ptr()` / `as_mut_ptr()` read the view's address, not its
        // elements: the operand (`*view` after the checker's rewrite) is inspected, not
        // copied, so a view of noncopyable `T` has a data pointer too (was E0205).
        const bool address =
            e.kind == Expr::PointerMethod && (e.text == "as_ptr" || e.text == "as_mut_ptr");
        for (const auto& arg : e.args) {
            auto value = expression(*arg, state, address);
            result.moves.insert(value.moves.begin(), value.moves.end());
        }
        return result;
    }
    }
}

} // namespace crux::borrow_internal
