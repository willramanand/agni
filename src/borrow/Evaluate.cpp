#include <algorithm>
#include <cstddef>
#include <iterator>
#include <optional>
#include <utility>
#include <vector>

#include "borrow/Cfg.hpp"
#include "borrow/Engine.hpp"
#include "borrow/Facts.hpp"
#include "borrow/FlowState.hpp"
#include "borrow/Places.hpp"
#include "borrow/Work.hpp"
#include "diagnostic_rules.hpp"
#include "model/Ast.hpp"
#include "model/Type.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni::borrow_internal {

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
  if (borrow_aborted()) {
    return unknown(e.type);
  }
  size_t held = state.held().size();
  auto held_results = state.held_results();
  auto value = evaluate(e, state, inspect);
  if (borrow_aborted()) {
    return unknown(e.type);
  }
  if (!state.reachable()) {
    state.clear_held();
    state.set_held_results({});
    return value;
  }
  if (state.held().size() < held) {
    fail_borrow(source, "E9000",
                "internal error: borrowing temporary stack imbalance", e.span);
    return unknown(e.type);
  }
  state.truncate_held(held);
  if (!inspect && !value.results.empty()) {
    if (any_result(e.type, value.results)) {
      held_results.definite = true;
    } else if (!function.generics.empty()) {
      for (const auto& path : value.results) {
        const auto* at = summary(path) ? summary_types[path.back()]
                                       : type_at(e.type, path, 0);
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
  if (borrow_aborted()) {
    return unknown(e.type);
  }
  return value;
}

Value BorrowChecker::evaluate(const Expr& e, State& state, bool inspect) {
  charge(1);
  const bool lang_text =
      (e.literal == Expr::Literal::Text || e.literal == Expr::Literal::CText ||
       e.literal == Expr::Literal::WText) &&
      e.type.ref_struct();
  if (e.kind == Expr::Integer &&
      (e.literal == Expr::Literal::Bytes ||
       e.literal == Expr::Literal::DirEntries || lang_text)) {
    // L4: `@build::embed` bytes: a shared loan on the static-text root (program
    // lifetime, never written); a text literal's StringView alike (D427, D776),
    // the loan at its one field (`data`, D781: an ordinary ref struct value).
    // SA.5: a `c"..."` / `w"..."` literal's CStr / WStr the same way (D785).
    Value result;
    const Access text{{global_root(static_text_name), {}}, {}, false, true};
    auto reference = borrow(e, text, false, state);
    if (borrow_aborted()) {
      return result;
    }
    if (lang_text) {
      reference.at = {0};
    }
    result.references.add(reference);
    return result;
  }
  switch (e.kind) {
    case Expr::Await: {
      // R9 step 3: an operation temporary is consumed; a named one is polled in
      // place (D1058, read here; step 5 makes it the loan holder across the
      // suspension).
      auto value = expression(*e.args[0], state, e.args[0]->is_place);
      if (borrow_aborted()) {
        return unknown(e.type);
      }
      if (cancellation && state.reachable()) {
        // The operand has been evaluated; a child polled by value stays there
        // until ready.
        if (!e.args[0]->is_place) {
          check_rollback(e.args[0]->type, value.results, e.span, on_await, -1);
          if (borrow_aborted()) {
            return unknown(e.type);
          }
        }
        charge(1 + state.pending().size());
        for (const int id : state.pending()) {
          if (const auto* local = state.local(id)) {
            check_rollback(local->type, local->pending_results, e.span,
                           on_await, id);
            if (borrow_aborted()) {
              return unknown(e.type);
            }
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
      if (borrow_aborted() || !state.reachable()) {
        return unknown(e.type);
      }
      if (!value.results.empty()) {
        state.set_held_results(outer);
        if (may_tag(value, {}, 1)) {
          auto error = projection(value, {1, 0}, *e.args[0]->type.error);
          verify_return(error, e.span);
          if (borrow_aborted()) {
            return unknown(e.type);
          }
          check_results(state, e.span, true);
          if (borrow_aborted()) {
            return unknown(e.type);
          }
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
      if (borrow_aborted() || !state.reachable()) {
        return unknown(e.type);
      }
      state.set_held_results(held_results);
      if (const auto& type = e.args[0]->type;
          type.reference() && type.element->form == Type::Result) {
        discharge(scrutinee, state, e.args[0]->span);
        if (borrow_aborted()) {
          return unknown(e.type);
        }
      }
      const auto referent = borrowed_referent(e, scrutinee, state);
      freeze_guards(e, scrutinee);
      state.truncate_held(outer_held);
      auto held = state.held();
      std::optional<State> joined;
      std::optional<Value> value;
      const bool has_struct_pattern =
          std::any_of(e.arms.begin(), e.arms.end(),
                      [](const auto& a) { return a->is_struct_pattern; });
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
            if (borrow_aborted()) {
              --scope;
              return unknown(e.type);
            }
            store(branch, arm->symbols[i], arm->types[i], std::move(payload),
                  scope, arm->span);
            if (borrow_aborted()) {
              --scope;
              return unknown(e.type);
            }
          }
        }
        prune(branch, liveness->arm(arm.get()));
        if (borrow_aborted()) {
          --scope;
          return unknown(e.type);
        }
        if (arm->guard) {  // D649: reads / borrows only (E0313 refuses moves)
          guard_expression(*arm, branch);
          if (borrow_aborted()) {
            --scope;
            return unknown(e.type);
          }
        }
        if (arm->body && !arm->expr) {  // RF2.d.2 (D1068): a leaving block arm
          leaving_arm(*arm->body, branch);
          if (borrow_aborted()) {
            --scope;
            return unknown(e.type);
          }
          close(branch, scope, arm->symbols.data(), arm->symbols.size());
          --scope;
          if (borrow_aborted()) {
            return unknown(e.type);
          }
          branch.set_held(held);
          branch.set_held_results(held_results);
          joined =
              joined ? unite(std::move(*joined), branch) : std::move(branch);
          continue;
        }
        // D1107: an `if` arm's straight-line statements run before its value,
        // their bindings in the arm scope (closed with the payload bindings
        // below).
        std::vector<int> arm_locals = arm->symbols;
        if (arm->body) {
          for (const auto& st : arm->body->statements) {
            if (!st || !branch.reachable()) {
              continue;
            }
            simple(*st, branch, held_results);
            if (borrow_aborted()) {
              --scope;
              return unknown(e.type);
            }
            if (st->kind == Stmt::Binding && st->symbol >= 0) {
              arm_locals.push_back(st->symbol);
            }
          }
        }
        auto result = expression(*arm->expr, branch);
        if (borrow_aborted()) {
          --scope;
          return unknown(e.type);
        }
        if (arm->terminates) {  // D1107: a `never` call value leaves
          branch.set_reachable(false);
        }
        // sp6f2: under the sparse engine the escape summary decides; a hit
        // replays the per-reference scan below (raising nothing = E9000).
        const bool scan =
            region_checks && branch.reachable() &&
            (!h_side() || escape_of(result.references).max_scope >= scope);
        if (borrow_aborted()) {
          --scope;
          return unknown(e.type);
        }
        for (const auto& reference :
             scan ? result.references.check() : no_loans()) {
          auto origin = root_scopes.find(
              loans.at(static_cast<size_t>(reference.loan)).path.root);
          if (origin != root_scopes.end() && origin->second >= scope) {
            fail_borrow_rule(
                source, diagnostic_rules::borrow_arm_escape, arm->span,
                e.text.starts_with("if")
                    ? "an `if` expression value cannot borrow a local of its "
                      "arm"
                    : "a match result cannot borrow an arm-local payload",
                "yield-reference",
                "Borrow a value declared outside the arm or return an owned "
                "value.",
                {},
                {{"loan", loans.at(static_cast<size_t>(reference.loan)).span,
                  "the borrowed value originates here"}});
            --scope;
            return unknown(e.type);
          }
        }
        if (borrow_aborted()) {
          --scope;
          return unknown(e.type);
        }
        if (scan && h_side()) {
          fail_borrow(
              source, "E9000",
              "internal error: the replay of a match result check raised "
              "nothing",
              arm->span);
          --scope;
          return unknown(e.type);
        }
        close(branch, scope, arm_locals.data(), arm_locals.size());
        --scope;
        if (borrow_aborted()) {
          return unknown(e.type);
        }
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
        if (borrow_aborted()) {
          return unknown(e.type);
        }
        if (reborrow_holders && e.type.reference()) {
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
      }
      if (borrow_aborted()) {
        return unknown(e.type);
      }
      if (!e.link_name.Empty()) {
        // HX1.4 (H4.3): a module-level value is never copied out unless Copy (a
        // `let p = STATIC;` duplicated a noncopyable static and dropped the
        // copy).
        if (!inspect && !e.type.copyable()) {
          fail_borrow(
              source, "E0205",
              "a noncopyable static cannot be copied or moved out; borrow it "
              "with `&`",
              e.span);
          return unknown(e.type);
        }
        return unknown(e.type);
      }
      if (e.symbol < 0 && e.type.integer()) {
        return unknown(e.type);
      }
      const auto* found = state.local(e.symbol);
      if (!found) {
        fail_borrow(source, "E9000",
                    "internal error: missing local in borrow checking", e.span);
        return unknown(e.type);
      }
      require_ready(*found, e.span);
      if (borrow_aborted()) {
        return unknown(e.type);
      }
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
        constexpr auto message =
            "an existing noncopyable value requires explicit move";
        reject_discard(e, *found, message);
        if (borrow_aborted()) {
          return unknown(e.type);
        }
        suggest_argument_move(e, state, message);
        if (borrow_aborted()) {
          return unknown(e.type);
        }
        fail_borrow(source, "E0205", message, e.span);
        return unknown(e.type);
      }
      if (!inspect && generic_results.tracks(e.type) &&
          !found->pending_results.empty()) {
        state.local_mut(e.symbol).pending_results.clear();
        found = state.local(e.symbol);
      }
      return found->value;
    }
    case Expr::Borrow:
      return evaluate_borrow(e, state);
    case Expr::RawAddress:
      // Spec 15 Raw memory rule 2 / D579: the place's move state is checked
      // (moved or partly moved -> E0201 / E0203 / E0206), but no loan is made
      // and no live loan is consulted, so `&raw` works under a live `&mut`. The
      // pointer carries no reference.
      places(*e.args[0], state);
      return {};
    case Expr::Move:
      return evaluate_move(e, state);
    case Expr::Index:
    case Expr::Dereference:
    case Expr::Member:
      return evaluate_place(e, state, inspect);
    case Expr::Length:
      for (const auto& place : places(*e.args[0], state)) {
        access(place, false, state, e.span);
        if (borrow_aborted()) {
          return unknown(e.type);
        }
      }
      return unknown(e.type);
    case Expr::ArrayLiteral: {
      // PF1.b (D1036): an array of borrowed elements holds the join of their
      // loans.
      Value joined = unknown(e.type);
      bool first = true;
      for (const auto& element : e.args) {
        auto item = expression(*element, state);
        if (borrow_aborted() || !state.reachable()) {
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
      // The element is evaluated once (even for count 0) and copied; the count
      // is constant. PF1.b: every copy holds the element's loans.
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
      if (borrow_aborted()) {
        return unknown(e.type);
      }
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
    case Expr::Call:
      return evaluate_call(e, state);
    case Expr::Initializer:
    case Expr::Variant: {
      auto result = unknown(e.type);
      result.results.clear();
      for (size_t i = 0; i < e.args.size(); ++i) {
        auto value = expression(*e.args[i], state);
        if (borrow_aborted()) {
          return unknown(e.type);
        }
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
      // DF.4a: a literal of a linear root type opens its own obligation (spec 9
      // Linear).
      if (e.type.form == Type::Result ||
          (e.type.form == Type::Named && e.type.traits &&
           e.type.traits->linear_root)) {
        result.results.insert(Projection{});
      }
      return result;
    }
    case Expr::Binary:
      if (e.text == "??" || e.text == "&&" || e.text == "||") {
        size_t held = state.held().size();
        auto held_results = state.held_results();
        auto left = expression(*e.args[0], state);
        if (borrow_aborted() || !state.reachable()) {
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
          // This branch proves absence, so the left operand holds no result
          // payload.
          right_state.set_held_results(held_results);
        }
        std::vector<int> right_pruned;
        auto outer_log = std::exchange(prune_log, &right_pruned);
        auto right = [&] {
          struct Restore {
            std::vector<int>*& slot;
            std::vector<int>* saved;
            ~Restore() { slot = saved; }
          } restore{prune_log, outer_log};
          return expression(*e.args[1], right_state);
        }();
        if (borrow_aborted()) {
          return unknown(e.type);
        }
        if (outer_log) {  // a nested operand's drops are drops of the enclosing
                          // one too
          outer_log->insert(outer_log->end(), right_pruned.begin(),
                            right_pruned.end());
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
    default:
      return evaluate_cast_and_intrinsics(e, state);
  }
}

}  // namespace Agni::borrow_internal
