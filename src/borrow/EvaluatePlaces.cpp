#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "borrow/Cfg.hpp"
#include "borrow/Engine.hpp"
#include "borrow/Facts.hpp"
#include "borrow/FlowState.hpp"
#include "borrow/Places.hpp"
#include "borrow/ReceiverViews.hpp"
#include "borrow/Work.hpp"
#include "diagnostic_rules.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "sema/linear.h"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "syntax/Identifier.hpp"
#include "typed_walk.hpp"

namespace Agni::borrow_internal {

void BorrowChecker::suggest_argument_move(const Expr& e, const State& state,
                                          const char* message) const {
  if (!current_call || !state.reachable()) {
    return;
  }
  const auto& args = current_call->args;
  const auto argument = std::ranges::find_if(
      args, [&](const auto& arg) { return arg.get() == &e; });
  if (argument == args.end()) {
    return;
  }
  const Expr* root = &e;
  bool deref_root = false;
  const bool direct_field =
      e.kind == Expr::Member && e.is_place && e.args.size() == 1;
  if (direct_field) {
    root = e.args.front().get();
    if (root->kind == Expr::Dereference && root->is_place &&
        root->args.size() == 1 &&
        (root->args.front()->type.reference() ||
         root->args.front()->type.form == Type::Owner)) {
      root = root->args.front().get();
      deref_root = true;
    }
  }
  if (root->kind != Expr::Name || !root->link_name.Empty() ||
      root->symbol < 0 || !ValidIdentifier(root->text) ||
      (direct_field && !ValidIdentifier(e.text))) {
    return;
  }
  const auto place = direct_field ? root->text + "." + e.text : root->text;
  const bool valid_span =
      e.span.m_Start < e.span.m_End && e.span.m_End <= source.m_Text.size();
  const std::string_view written =
      valid_span ? std::string_view(source.m_Text)
                       .substr(e.span.m_Start, e.span.m_End - e.span.m_Start)
                 : std::string_view{};
  if (deref_root && written != place) {
    return;
  }
  auto diagnostic = diagnostic_rules::error(
      source, diagnostic_rules::consume_argument, e.span, message,
      "pass-by-value", "Use `move` only if the caller can give up this value.");
  auto& facts = *diagnostic.m_Facts;
  facts.m_Place = place;
  if (receiver_views && current_call->dyn_slot == -1) {
    const auto [unit, callee] = receiver_views->callee(*current_call);
    const auto index = static_cast<size_t>(argument - args.begin());
    if (callee && unit < program.units.size() &&
        index < callee->parameters.size()) {
      const auto* declaration = program.units[unit]->source;
      const auto span = callee->parameters[index].span;
      if (declaration && span.m_Start < span.m_End &&
          span.m_End <= declaration->m_Text.size()) {
        facts.m_Origin.push_back({"contract", declaration->Locate(span),
                                "this parameter takes its argument by value"});
      }
    }
  }
  bool can_suggest = receiver_views && !checking_guard &&
                     current_call->dyn_slot == -1 &&
                     !current_call->operands_first && !registering_defer &&
                     e.span.m_Start > current_call->span.m_Start &&
                     e.span.m_End <= current_call->span.m_End && valid_span &&
                     !e.type.contains_borrow() && !deref_root;
  if (can_suggest && direct_field) {
    const auto owner = program.structures->find(root->type.name);
    can_suggest = !root->type.reference() && root->type.form != Type::Owner &&
                  owner != program.structures->end() &&
                  !owner->second->has_destructor();
  }
  if (can_suggest) {
    const auto* local = state.local(root->symbol);
    can_suggest = written == place && local && local->status == Local::Ready &&
                  local->moved_fields.empty() &&
                  !place_index.loaned(local_root(root->symbol)) &&
                  isolated_move(e, *root, current_call->span.m_Start);
  }
  if (can_suggest) {
    facts.m_Reviews.push_back(move_edit(e));
  }
  fail_borrow(source, std::move(diagnostic));
}

bool BorrowChecker::isolated_move(const Expr& e, const Expr& root,
                                  size_t start) const {
  // Liveness tracks holders of loans, not every owner. A second use in
  // this call, a later use, a loop or a write back to the same binding
  // can make a move invalid even when the argument itself is ready.
  const auto encloses = [&](Span span) {
    return span.m_Start <= e.span.m_Start && e.span.m_End <= span.m_End;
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
    if (use && use != &root && use->kind == Expr::Name &&
        use->symbol == root.symbol && use->span.m_Start >= start) {
      return false;
    }
    const auto* st = instruction.stmt;
    // Lazy defers run in reverse order at exit. The liveness graph omits owner
    // reads, so inspect the deferred body before offering a move at any earlier
    // use.
    if (st && st->kind == Stmt::Defer &&
        instruction.kind == borrow_cfg::Instruction::Before) {
      bool deferred = false;
      typed_walk::walk_reach_stmt_impl(
          *st,
          [&](const Expr& x) {
            if (x.kind == Expr::Name && x.link_name.Empty() &&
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

void BorrowChecker::reject_discard(const Expr& e, const Local& local,
                                   const char* message) const {
  if (e.symbol < 0 || !e.link_name.Empty() || !ValidIdentifier(e.text)) {
    return;
  }
  for (const auto& step : cfg.instructions) {
    const auto* st = step.stmt;
    if (!st || st->kind != Stmt::Discard || st->destructure_end ||
        st->expr.get() != &e) {
      continue;
    }
    auto diagnostic = diagnostic_rules::error(
        source, diagnostic_rules::discard_owner, e.span, message, "discard",
        "Discard consumes the owner. Keep the value if it is still needed or "
        "borrowed.");
    auto& facts = *diagnostic.m_Facts;
    binding_origin(facts, e.symbol, "owner '");
    const std::string_view text = source.m_Text;
    if (receiver_views && !checking_guard && !registering_defer &&
        !current_call && !facts.m_Origin.empty() && facts.m_Place == e.text &&
        local.status == Local::Ready && local.moved_fields.empty() &&
        !e.type.contains_borrow() &&
        !place_index.loaned(local_root(e.symbol)) &&
        st->span.m_Start < e.span.m_Start && e.span.m_Start < e.span.m_End &&
        e.span.m_End <= text.size() &&
        text.substr(st->span.m_Start).starts_with("discard") &&
        text.substr(e.span.m_Start, e.span.m_End - e.span.m_Start) == e.text &&
        isolated_move(e, e, st->span.m_Start)) {
      facts.m_Notes.push_back("Write `discard move " + facts.m_Place +
                            "` only if its lifetime should end here.");
      facts.m_Reviews.push_back(move_edit(e));
    }
    fail_borrow(source, std::move(diagnostic));
    return;
  }
}

Value BorrowChecker::evaluate_borrow(const Expr& e, State& state) {
  Value value;
  const bool mut = e.type.form == Type::MutableReference;
  if (const Expr* pointer = raw_deref_pointer(*e.args[0])) {
    // H2.2c (D662): `&*p` / `&(*p).f` (unsafe) has no loan path of its own:
    // the reference borrows the pointer's place instead (scoped like `&p`,
    // D660), so it never outlives the pointer and the pointer is not
    // reassigned meanwhile. RF1.j (F-017): the pointer place is read once,
    // so `&(*self.ptr).f` (the receiver of `(*self.ptr).f.m()`) does not
    // read `self` after its last use.
    const auto pointer_places = places(*pointer, state);
    if (borrow_aborted()) {
      return value;
    }
    for (const Expr* at = e.args[0].get(); at->kind != Expr::Dereference;
         at = at->args[0].get()) {
      if (at->kind == Expr::Index) {
        expression(*at->args[1], state);
        if (borrow_aborted()) {
          return value;
        }
      }
    }
    if (state.reachable()) {
      // A shared loan on the pointer, even for `&mut *p`: the pointee's
      // exclusivity is the unsafe block's contract, not the pointer
      // binding's. CX-688: the loan anchors the pointee place a deref
      // through the reference reaches (referent_path), exclusive for `&mut
      // *p`.
      for (const auto& place : pointer_places) {
        const auto reference = borrow(e, place, false, state);
        if (borrow_aborted()) {
          return value;
        }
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
  if (borrow_aborted()) {
    deref_carried.clear();
    return value;
  }
  value = borrow_places(e, e.args[0]->type, paths, mut, state);
  deref_carried.clear();
  return value;
}

Value BorrowChecker::evaluate_move(const Expr& e, State& state) {
  const auto& operand = *e.args[0];
  const bool projected =
      generic_results.tracks(e.type) && operand.is_place &&
      (operand.kind == Expr::Dereference || operand.kind == Expr::Member);
  consume_next = projected;
  auto value = expression(operand, state, true);
  consume_next = false;
  if (borrow_aborted()) {
    return value;
  }
  if (generic_results.tracks(e.type) && !projected) {
    consume(places(operand, state), state);
    if (borrow_aborted()) {
      return value;
    }
  }
  if (!e.type.copyable()) {
    if (e.args[0]->kind == Expr::Member) {
      move_field(e, value, state);
      return value;
    }
    if (e.args[0]->kind == Expr::Index) {
      // DF.1a (D-DF8): an element is borrowed or replaced, never moved out.
      fail_borrow(
          source, "E0206",
          "cannot move out of an array or view element; borrow it "
          "(`&a[i]`) or take it with `memory::replace(&mut a[i], v)` "
          "(`view.swap(i, j)` exchanges two elements)",
          e.span);
      return value;
    }
    if (e.args[0]->kind == Expr::Name && !e.args[0]->link_name.Empty()) {
      fail_borrow(source, "E0205",
                  "a static is never moved out; borrow it with `&`", e.span);
      return value;
    }
    if (e.args[0]->kind != Expr::Name) {
      fail_borrow(source, "E0901",
                  "partial moves of noncopyable places are not implemented",
                  e.span);
      return value;
    }
    int id = e.args[0]->symbol;
    // DF.3b slice 6: a move conflicts with every live loan on the place,
    // whatever its type. Gating on `needs_cleanup()` let a generic body
    // move a borrowed `T` (T may be a drop type) and a ref struct carry
    // `&mut` loans past the move.
    for (const auto& place : places(*e.args[0], state)) {
      if (borrow_aborted()) {
        return value;
      }
      access(place, true, state, e.span);
      if (borrow_aborted()) {
        return value;
      }
    }
    if (borrow_aborted()) {
      return value;
    }
    state.local_mut(id).status = Local::Moved;
    state.local_mut(id).move_site = {e.span, e.inferred_capture};
    record_move(source, e.span,
                e.args[0]->span);  // R3d.5 facts hook (D260)
    state.local_mut(id).value.references.clear();
    value.moves.insert(id);
  }
  return value;
}

Value BorrowChecker::evaluate_place(const Expr& e, State& state,
                                    bool inspect) {
  if (e.kind == Expr::Index) {
    if (!inspect && !e.type.copyable()) {
      fail_borrow(
          source, "E0205",
          "a noncopyable array or view element cannot be copied out; borrow "
          "it (`&a[i]`) or take it with `memory::replace(&mut a[i], v)`",
          e.span);
      return unknown(e.type);
    }
    if (!e.type.contains_borrow()) {
      for (const auto& place : places(e, state)) {
        access(place, false, state, e.span);
        if (borrow_aborted()) {
          return unknown(e.type);
        }
      }
      return unknown(e.type);
    }
    if (!e.is_place) {
      // PF1.b (D1036): an element of an array value holds all of the array's
      // loans.
      auto base = expression(*e.args[0], state);
      if (borrow_aborted()) {
        return unknown(e.type);
      }
      if (state.reachable()) {
        expression(*e.args[1], state);
        if (borrow_aborted()) {
          return unknown(e.type);
        }
      }
      return projection(base, {}, e.type);
    }
  }
  if (!inspect && !e.type.copyable()) {
    constexpr auto message =
        "noncopyable field requires explicit `move` (`move x.field`), "
        "borrow "
        "(`&x.field`), or struct destructuring";
    suggest_argument_move(e, state, message);
    if (borrow_aborted()) {
      return unknown(e.type);
    }
    if (!e.is_place) {
      fail_borrow_rule(
          source, diagnostic_rules::temporary_field, e.span, message,
          "consume-field",
          "The checker needs a named owner to track the move. Bind the "
          "record first, then explicitly move the field from that binding.",
          {},
          {{"expression", e.args[0]->span,
            "this field has no stable owner"}});
      return unknown(e.type);
    }
    fail_borrow(source, "E0205", message, e.span);
    return unknown(e.type);
  }
  if (e.is_place) {
    // Consumed (a copy, or the operand of `move`): its obligations go with
    // the value. Evaluated once: a second walk would see a pruned reference
    // (R4a.7).
    const bool take = std::exchange(consume_next, false) || !inspect;
    deref_carried.clear();
    const auto accessed = places(e, state);
    if (borrow_aborted()) {
      return unknown(e.type);
    }
    if (take && e.type.contains_obligation() && accessed.size() > 1) {
      // Which referent the copy came from is unknown, so no obligation can
      // be cleared: the same rule as `discharge` (D148).
      for (const auto& place : accessed) {
        const auto* local = local_find(state, place.path);
        if (local &&
            !project_results(local->pending_results, place.path.fields)
                 .empty()) {
          lost_result(e.span, "read-result");
          return unknown(e.type);
        }
      }
    }
    std::optional<Value> result;
    for (const auto& place : accessed) {
      if (reborrow_holders) {
        Access holder = place;
        holder.mut = true;
        holder.held_limit = reborrow_holders->held_limit;
        access(holder, true, state, reborrow_holders->span,
               reborrow_holders->site);
        if (borrow_aborted()) {
          return unknown(e.type);
        }
        reborrow_holders->places.push_back(std::move(holder));
      } else {
        access(place, false, state, e.span);
        if (borrow_aborted()) {
          return unknown(e.type);
        }
      }
      if (generic_results.tracks(e.type) || e.type.contains_borrow()) {
        // A copy out of a reference parameter's referent starts fresh
        // obligations; the referent's stay with the caller (D148).
        // R4b b6: a borrowed field of a ref struct local copies its loans.
        // D1031: a fresh arena place is no local's storage.
        const bool fresh =
            recorded_carried(place.path.root, place.path.fields) ||
            std::any_of(place.path.fields.begin(), place.path.fields.end(),
                        fresh_field);
        const auto* local = fresh ? nullptr : local_find(state, place.path);
        // R4b b7: through a `&R` parameter, the field's carried loans
        // (D745).
        std::optional<std::vector<Reference>> carried;
        if (e.type.contains_borrow() && !local) {
          if (static_text_root(place.path.root)) {
            std::vector<std::pair<Projection, Type::Form>> paths;
            borrow_paths(e.type, {}, paths);
            if (borrow_aborted()) {
              return unknown(e.type);
            }
            const Access text{
                {global_root(static_text_name), {}}, {}, false, true};
            std::vector<Reference> static_refs;
            for (const auto& [at, kind] : paths) {
              if (kind == Type::MutableReference) {
                continue;
              }
              auto r = borrow(e, text, false, state);
              if (borrow_aborted()) {
                return unknown(e.type);
              }
              r.at = at;
              static_refs.push_back(std::move(r));
            }
            carried = std::move(static_refs);
          } else {
            carried = carried_references(state, place.path, {}, e.type);
          }
        }
        if (e.type.contains_borrow() && !carried &&
            (!local ||
             obligation_prefix(place.path.fields) != place.path.fields)) {
          fail_borrow_rule(
              source, diagnostic_rules::indirect_field, e.span,
              "a borrowed field read through a reference is not supported "
              "yet",
              "read-field",
              "The checker cannot trace the field's loans through this "
              "reference. Pass the borrowed field directly instead.",
              {},
              {{"expression", e.span,
                "this read needs the field's inner loans"}});
          return unknown(e.type);
        }
        auto projected =
            local && obligation_prefix(place.path.fields) ==
                         place.path.fields
                ? projection(local->value, place.path.fields, e.type)
                : unknown(e.type);
        if (carried) {
          for (const auto& reference : *carried) {
            projected.references.add(reference);
          }
        }
        result = result ? unite(std::move(*result), projected)
                        : std::move(projected);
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
    if (borrow_aborted()) {
      return unknown(e.type);
    }
    if (e.kind != Expr::Member) {
      return unknown(e.type);
    }
    const Projection prefix{e.field_indices[0]};
    expand_toward(base.results, prefix, false);
    if (borrow_aborted()) {
      return unknown(e.type);
    }
    for (const auto& path : base.results) {
      if (!within(path, prefix) && result_position(e.args[0]->type, path)) {
        fail_borrow(source, "E0301",
                    "field selection would discard an unhandled result in "
                    "another field",
                    e.span);
        return unknown(e.type);
      }
    }
    for (const auto& path : base.results) {
      if (!within(path, prefix) && abandon_path(e.args[0]->type, path)) {
        std::string what =
            "field selection would drop a linear value in another "
            "field or the value itself";
        what += LinearConsumeHint(program, e.args[0]->type);
        fail_borrow_rule(
            source, diagnostic_rules::linear_projection, e.span,
            std::move(what), "select-field",
            "Bind the aggregate and consume all its linear values.", {},
            {{"expression", e.args[0]->span,
              "this aggregate contains a linear value"}});
        return unknown(e.type);
      }
    }
    return projection(base, prefix, e.type);
  }
  return unknown(e.type);
}

}  // namespace Agni::borrow_internal
