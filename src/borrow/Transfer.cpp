#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "borrow/Cfg.hpp"
#include "borrow/Engine.hpp"
#include "borrow/Facts.hpp"
#include "borrow/FlowState.hpp"
#include "borrow/LoanSet.hpp"
#include "borrow/options/BorrowOptions.hpp"
#include "borrow/Places.hpp"
#include "borrow/Sparse.hpp"
#include "borrow/Work.hpp"
#include "diagnostic_rules.hpp"
#include "language/LangItems.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "sema/linear.h"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni::borrow_internal {

void BorrowChecker::simple(const Stmt& st, State& state,
                           State::HeldResults outer) {
  FullExprScope full_expr(*this);
  if (borrow_aborted()) {
    return;
  }
  switch (st.kind) {
    case Stmt::Binding: {
      generic_results.storage(st.type);
      if (st.name.StartsWith("$s")) {
        for_heads.push_back(
            st.span);  // L1 slice 2: a `for` loop's view / iterator
      }
      if (st.destructure) {
        destructured.insert(
            st.symbol);  // R4-4: its fields move out past a destructor
      }
      if (!st.expr) {
        // D1121: `let x = if ..;` in statement form: x starts unset (as moved
        // out), and each arm of the `if` statement after it assigns x.
        store(state, st.symbol, st.type, Value{}, scope, st.span);
        if (state.reachable()) {
          auto& local = state.local_mut(st.symbol);
          local.status = Local::Moved;
          local.move_site = {st.span};
        }
        break;
      }
      auto value = expression(*st.expr, state);
      if (borrow_aborted() || !state.reachable()) {
        return;
      }
      store_local(state, st.symbol, st.type, std::move(value), scope, st.span,
                  *st.expr);
      break;
    }
    case Stmt::Assign: {
      // c7 slice 4 (D736): `a[i] = v` through `a.index_mut(i)` evaluates `v`
      // first, so the
      // `&mut a` loan of the place starts after the operands (`b[0] = b[1]`).
      const Expr& right = st.op == "=" ? *st.expr : *st.expr->args[1];
      // DF.2b (D759): the value may move the place out once (see move_restore).
      struct RestoreScope {
        BorrowChecker& owner;
        const Expr *place, *value;
        const std::vector<Access>* targets;
        bool moved;
        ~RestoreScope() {
          owner.restore_place = place;
          owner.restore_value = value;
          owner.restore_targets = targets;
          owner.restore_moved = moved;
        }
      } restore_scope{*this, restore_place, restore_value, restore_targets,
                      restore_moved};
      restore_place = nullptr;
      // HX1.2 (D1000): overwriting a whole local drops its old value after the
      // right side is evaluated, which already released the loans the old value
      // held; keep them for the drop's exclusive use (below), unless the right
      // side moved the old value out.
      LoanSet overwritten;
      bool target_ready = false;
      if (st.op == "=" && st.place->kind == Expr::Name &&
          st.place->link_name.Empty()) {
        const auto* old = state.local(st.place->symbol);
        target_ready = old && old->status == Local::Ready;
        if (old && old->status != Local::Moved &&
            old->type.drop_reads_loans()) {
          overwritten = old->value.references.def();
        }
      } else if (st.op == "=" && st.place->type.drop_reads_loans()) {
        // HX1.3: a field / referent overwrite (`h.g = G{..}`, `*pg = ..`) drops
        // the old value too. Its carried loans are among those of the place's
        // root local (the holder, or the reference reaching it: a reference
        // carries its referent's loans, D765), so the drop uses all of them (a
        // superset, sound; imprecise: a sibling field's reborrow live across
        // the overwrite is E0202, debt row, seed FO1).
        const Expr* root = st.place.get();
        while (
            (root->kind == Expr::Member || root->kind == Expr::Dereference) &&
            !root->args.empty()) {
          root = root->args[0].get();
        }
        if (root->kind == Expr::Name && root->link_name.Empty()) {
          const auto* holder = state.local(root->symbol);
          if (holder && holder->status != Local::Moved) {
            overwritten = holder->value.references.def();
          }
        }
      }
      std::optional<Value> early;
      if (st.value_first) {
        early = expression(right, state);
        if (borrow_aborted() || !state.reachable()) {
          return;
        }
      }
      auto targets = places(*st.place, state, st.op == "=");
      if (borrow_aborted()) {
        return;
      }
      // A destination address into a heap allocation must survive evaluation of
      // the RHS. Reserve each owning handle crossed to reach it; payload reads
      // remain permitted.
      for (auto& target : targets) {
        for (size_t i = 0; i < target.path.fields.size(); ++i) {
          if (target.path.fields[i] != owner_deref) {
            continue;
          }
          auto handle = target;
          handle.path.fields.resize(i);
          handle.handle_read = true;
          access(handle, false, state, st.span);
          if (borrow_aborted()) {
            return;
          }
          auto reservation = borrow(*st.place, handle, false, state);
          if (borrow_aborted()) {
            return;
          }
          target.permits.insert(reservation.loan);
          add_parent(target, reservation.loan);
          state.hold({reservation, target.certain});
        }
      }
      if (st.op != "=") {
        for (const auto& place : targets) {
          access(place, false, state, st.span, nullptr, st.place.get());
          if (borrow_aborted()) {
            return;
          }
        }
      } else if (!st.value_first) {
        restore_place = st.place.get();
        restore_value = &right;
        restore_targets = &targets;
        restore_moved = false;
      }
      auto value = early ? std::move(*early) : expression(right, state);
      if (borrow_aborted() || !state.reachable()) {
        return;
      }
      same_loan_store(*st.place, targets, value, state, st.span);
      if (borrow_aborted()) {
        return;
      }
      if (st.place->kind != Expr::Name && !overwritten.empty() &&
          !std::ranges::all_of(targets, [&](const Access& target) {
            return moved_out(state, target.path);
          })) {
        // HX1.3: the old field / referent value is dropped here (D1000's
        // exclusive use), unless the right side or an earlier move took it out
        // (a hole refill).
        drop_carried(overwritten, state, st.span);
        if (borrow_aborted()) {
          return;
        }
      }
      for (const auto& place : targets) {
        for (int id : value.moves) {
          if (place.path.root == local_root(id)) {
            fail_borrow(source, "E0205",
                        "overlapping move/reassignment is forbidden", st.span);
            return;
          }
        }
        // D110: the right side moved a field the target lies in (`x.a.b =
        // f(move x.a)`): the destination is no longer the local's storage.
        if (const auto* local = local_find(state, place.path);
            local && !local->moved_fields.empty()) {
          // One probe per strict prefix of the target, not a scan (R4a.8
          // review).
          const auto& fields = place.path.fields;
          for (size_t length = 0; length < fields.size(); ++length) {
            const Projection prefix(
                fields.begin(),
                fields.begin() + static_cast<ptrdiff_t>(length));
            const auto moved = moved_at(local->moved_fields, prefix);
            if (moved != local->moved_fields.end() && moved->path == prefix) {
              fail_borrow(source, "E0205",
                          "overlapping move/reassignment is forbidden", st.span);
              return;
            }
          }
        }
        access(place, true, state, st.span, nullptr, st.place.get());
        if (borrow_aborted()) {
          return;
        }
        if (!state.pending().empty() && place.path.root.is_local() &&
            program.is_lang_item(LangItem::LocalExecutor, st.place->type)) {
          update_registrations(state, place.path.root.symbol(),
                               Local::unknown_executor);
        }
        if (auto parameter = whole_parameter(place.path, st.place->type);
            !cancellation && parameter) {
          function.replaces_parameters[*parameter] = true;
          function.replacement_spans[*parameter] = st.span;
        }
      }
      if (st.place->kind == Expr::Name && !st.place->link_name.Empty()) {
        // R6a.7 slice 4: an `extern C var` is C storage (C-compatible, no
        // borrows, results or cleanup), not a local the checker tracks.
      } else if (st.place->kind == Expr::Name) {
        int id = st.place->symbol;
        if (const auto& old = state.local_at(id);
            !old.pending_results.empty()) {
          if (any_result(old.type, old.pending_results)) {
            fail_borrow(source, "E0301",
                        "a result cannot be overwritten before it is handled "
                        "or discarded",
                        st.span);
            return;
          }
          if (abandon_paths(old.type, old.pending_results)) {
            fail_linear(
                old,
                "a linear value cannot be overwritten before it is consumed",
                st.span, id, "overwrite");
            return;
          }
        }
        // A field of a statement temporary is a place. Reading it need not
        // propagate moves from the initializer of its base into the result.
        // Check the target's transition too, preserving refills of existing
        // holes.
        if (value.moves.contains(id) ||
            (target_ready && state.local_at(id).status != Local::Ready &&
             !narrows_local(right, id))) {
          fail_borrow(
              source, "E0205",
              "self-move and overlapping move/reassignment are forbidden",
              st.span);
          return;
        }
        // HX1.2 (D1000): the old value is dropped here, before the new one is
        // stored.
        if (state.local_at(id).status != Local::Moved) {
          drop_carried(overwritten, state, st.span);
          if (borrow_aborted()) {
            return;
          }
        }
        const int level = state.local_at(id).scope;
        store_local(state, id, st.type, std::move(value), level, st.span,
                    right);
      } else if (st.place->kind == Expr::Index) {
        // PF1.b (D1036): an element write is a weak update of the array's loans
        // (the index is unknown, so every other element may still hold the old
        // ones). Stores through a reference were refused by same_loan_store
        // (E0204).
        if (st.place->type.contains_borrow()) {
          for (const auto& target : targets) {
            auto* local = local_at(state, target.path);
            if (!local) {
              continue;
            }
            for (auto reference : value.references.def()) {
              reference.at.insert(reference.at.begin(),
                                  target.path.fields.begin(),
                                  target.path.fields.end());
              local->value.references.add(reference);
            }
            // Variant facts below the element are unknown now (any element).
            std::erase_if(local->value.tags, [&](const auto& fact) {
              return within(fact.first, target.path.fields);
            });
            if (!local->value.references.empty()) {
              state.add_borrower(target.path.root.symbol());
              state.touch(target.path.root.symbol());
              note_holder(local->value.references, target.path.root.symbol(),
                          Agni::Borrow::NoteSite::Field);
            }
          }
        }
      } else {
        // Array elements are copyable values without references or result
        // obligations.
        for (const auto& target : targets) {
          auto* local = local_at(state, target.path);
          if (!local) {
            // DF.4a: a store through a reference would drop the linear value
            // there unless it refills a field this body moved out (K16a hole).
            if (st.place->type.contains_linear() &&
                !refills_hole(state, target.path)) {
              std::string what =
                  "a linear value behind a reference cannot be "
                  "overwritten (the old value would be dropped)";
              what += LinearConsumeHint(program, st.place->type);
              fail_borrow_rule(
                  source, diagnostic_rules::linear_indirect, st.span,
                  std::move(what), "overwrite-through-reference",
                  "Keep ownership of the old value so it can be consumed.", {},
                  {{"expression", st.place->span,
                    "the old value is behind this reference"}});
              return;
            }
            restore_hole(state, target.path);
            continue;
          }
          // A returned borrow designates some subplace of `prefix`: a result
          // written there may replace any of its results (D149).
          const auto prefix = obligation_prefix(target.path.fields);
          const bool widened = prefix.size() != target.path.fields.size() &&
                               generic_results.tracks(st.place->type);
          if (const auto old =
                  project_results(local->pending_results,
                                  widened ? prefix : target.path.fields);
              !old.empty()) {
            const Type* at =
                widened ? type_at(local->type, prefix, 0) : &st.place->type;
            if (!at || any_result(*at, old)) {
              fail_borrow(source, "E0301",
                          "a result field cannot be overwritten before it is "
                          "handled or discarded",
                          st.span);
              return;
            }
            if (abandon_paths(*at, old)) {
              fail_linear(
                  *local,
                  "a linear field cannot be overwritten before it is consumed",
                  st.span, target.path.root.symbol(), "overwrite-field");
              return;
            }
          }
          if (widened) {
            reinstate(target.path, st.place->type, state);
            continue;
          }
          local->task_executor = Local::unknown_executor;
          embed(local->value, target.path.fields, value);
          // D110: the field (and every field moved below it) is initialised
          // again. They are contiguous from the target's lower bound; the erase
          // shifts the later entries, charged like the insert in move_field.
          auto& moved = local->moved_fields;
          const auto first = moved_at(moved, target.path.fields);
          auto last = first;
          while (last != moved.end() &&
                 prefix_of(target.path.fields, last->path)) {
            ++last;
          }
          if (first != last) {
            charge(static_cast<uint64_t>(moved.end() - first));
            if (borrow_aborted()) {
              return;
            }
            moved.erase(first, last);
          }
          if (!local->value.references.empty()) {
            state.add_borrower(target.path.root.symbol());
            state.touch(target.path.root.symbol());
            note_holder(local->value.references, target.path.root.symbol(),
                        Agni::Borrow::NoteSite::Field);
          }
          replace_results(local->pending_results, target.path.fields,
                          value.results);
          if (!local->pending_results.empty()) {
            state.add_pending(target.path.root.symbol());
          }
        }
      }
      break;
    }
    case Stmt::Expression:
    case Stmt::Discard:
      if (st.destructure_end) {
        auto& local = state.local_mut(st.expr->symbol);
        if (st.consume_self) {
          if (local.status != Local::Ready) {
            fail_local_moved(local, "'self' was already moved or consumed",
                             st.span);
            return;
          }
          for (const auto& place : place_paths(*st.expr, state)) {
            if (borrow_aborted()) {
              return;
            }
            access(place, true, state, st.span);
            if (borrow_aborted()) {
              return;
            }
          }
          if (borrow_aborted()) {
            return;
          }
          if (const auto s_it = program.structures->find(local.type.name.str());
              s_it != program.structures->end()) {
            for (size_t fi = 0; fi < s_it->second->fields.size(); ++fi) {
              const auto& field = s_it->second->fields[fi];
              const Projection field_path{fi};
              const auto mv = moved_at(local.moved_fields, field_path);
              const bool moved_out = mv != local.moved_fields.end() &&
                                     mv->path == field_path && mv->certain;
              if (!moved_out && field.type.contains_linear()) {
                fail_borrow(
                    source, "E0208",
                    "'consume self;' cannot drop unconsumed linear field '" +
                        field.name + "'",
                    st.span);
                return;
              }
              if (!moved_out && field.type.contains_result()) {
                fail_borrow(
                    source, "E0301",
                    "'consume self;' cannot drop unhandled result field '" +
                        field.name + "'",
                    st.span);
                return;
              }
            }
          }
          record_move(source, st.span, st.expr->span);
        }
        // R4-4: every obligation-bearing field moved out (checker: `..` hides
        // none), so the destructured value ends here, root obligation included.
        abandon_paths(local.type, local.pending_results);
        local.pending_results = {};
        local.status = Local::Moved;
        local.move_site = {st.span};
        local.value.references.clear();
        break;
      }
      if (auto value = expression(*st.expr, state);
          st.kind == Stmt::Expression && !borrow_aborted()) {
        abandon_paths(st.expr->type, value.results);
      }
      if (borrow_aborted()) {
        return;
      }
      break;
    case Stmt::Defer:
      // L7.7: registration executes nothing eagerly; body runs at exit edges in
      // ForwardBuilder.
      break;
    default:
      fail_borrow(
          source, "E9000",
          "internal error: control flow reached a simple statement",
          st.span);
      return;
  }
  if (borrow_aborted() || !state.reachable()) {
    return;
  }
  state.clear_held();
  state.set_held_results(outer);
  prune(state, liveness->after(&st));
}

void BorrowChecker::static_defs_check(uint32_t block, size_t index,
                                      size_t mark) {
  if (!step_defs) {
    return;
  }
  MeterPause pause;
  const auto& log = *borrow_sparse::writes();
  std::unordered_set<int> died;
  for (size_t i = mark; i < log.size(); ++i) {
    if (log[i].second == -3) {
      died.insert(log[i].first);
    }
  }
  for (size_t i = mark; i < log.size(); ++i) {
    const auto [id, origin] = log[i];
    if (origin == -3 || died.contains(id) ||
        step_defs->contains(block, index, id)) {
      continue;
    }
    fail_borrow(source, "E9000",
                "internal error: static defs miss symbol " +
                    std::to_string(id) + " (block " +
                    std::to_string(block) + ", step " +
                    std::to_string(index) + ")",
                function.span);
    return;
  }
}

void BorrowChecker::transfer(const borrow_cfg::Forward& graph,
                             const borrow_cfg::ForwardBlock& block, State state,
                             std::vector<std::optional<State>>& outs) {
  using borrow_cfg::Step;
  outs.assign(block.succ_count, std::nullopt);
  // sp6h static-defs hook: each step's writes (and the branch's) checked
  // against its row.
  struct StaticLog {
    bool own;
    explicit StaticLog(BorrowChecker& self)
        : own(self.step_defs != nullptr && borrow_sparse::writes() == nullptr) {
      if (own) {
        self.static_log.clear();
        borrow_sparse::writes() = &self.static_log;
      }
    }
    StaticLog(const StaticLog&) = delete;
    StaticLog& operator=(const StaticLog&) = delete;
    ~StaticLog() {
      if (own) {
        borrow_sparse::writes() = nullptr;
      }
    }
  } static_scope(*this);
  const auto block_at = static_cast<uint32_t>(&block - graph.blocks.data());
  const auto steps = graph.block_steps(block_at);
  size_t step_index = 0, mark = 0;
  auto start_step = [&](size_t index) {
    step_index = index;
    mark = borrow_sparse::writes() ? borrow_sparse::writes()->size() : 0;
  };
  auto defs_check = [&] { static_defs_check(block_at, step_index, mark); };
  for (size_t index = 0; index < steps.size(); ++index) {
    if (borrow_aborted()) {
      return;
    }
    const auto& step = steps[index];
    if (!state.reachable()) {
      return;
    }
    start_step(index);
    scope = step.level;
    switch (step.kind) {
      case Step::Enter:
        charge(1);
        prune(state, liveness->before(step.stmt));
        break;
      case Step::Simple:
        simple(*step.stmt, state);
        break;
      case Step::Close: {
        const auto scope_syms = graph.scope_symbols(step.scope);
        close(state, step.level, scope_syms.data(), step.count);
        break;
      }
      case Step::Prune:
        prune(state, liveness->after(step.stmt));
        break;
      case Step::ClearHeld:
        state.clear_held();
        break;
      case Step::ArmExpr: {
        FullExprScope full_expr(*this);
        expression(*step.arm->expr, state);
        break;
      }
      case Step::ArmGuard:
        guard_expression(*step.arm, state);
        break;
      case Step::Return: {
        const auto& st = *step.stmt;
        if (st.expr) {
          FullExprScope full_expr(*this);
          auto value = expression(*st.expr, state);
          if (borrow_aborted()) {
            return;
          }
          if (!state.reachable()) {
            defs_check();  // the expression's writes before it diverged
            return;
          }
          check_holes(state,
                      st.span);  // K16a: before the result's loans are read
          if (borrow_aborted()) {
            return;
          }
          verify_return(value, st.span);
          if (borrow_aborted()) {
            return;
          }
        }
        state.set_held_results({});
        // DF.4a: `return err(..)` is an error exit (linear values clean up).
        check_results(
            state, st.span,
            st.expr && st.expr->result_constructor && st.expr->text == ".err");
        if (borrow_aborted()) {
          return;
        }
        defs_check();
        return;
      }
      case Step::ReturnEval: {
        const auto& st = *step.stmt;
        if (st.expr) {
          FullExprScope full_expr(*this);
          auto value = expression(*st.expr, state);
          if (borrow_aborted()) {
            return;
          }
          if (!state.reachable()) {
            defs_check();
            return;
          }
          check_holes(state, st.span);
          if (borrow_aborted()) {
            return;
          }
          verify_return(value, st.span);
          if (borrow_aborted()) {
            return;
          }
          state.defer({&st, -1, {std::move(value)}});
        }
        state.set_held_results({});
        break;
      }
      case Step::ReturnFinish: {
        state.drop_deferred_if(
            [](const Deferred& action) { return action.scope == -1; });
        const bool error_exit =
            !step.stmt ||
            (step.stmt->expr && step.stmt->expr->result_constructor &&
             step.stmt->expr->text == ".err");
        check_results(state, step.stmt ? step.stmt->span : function.span,
                      error_exit);
        if (borrow_aborted()) {
          return;
        }
        defs_check();
        return;
      }
      case Step::End:
        check_results(state, function.span, false);
        if (borrow_aborted()) {
          return;
        }
        defs_check();
        return;
    }
    if (borrow_aborted()) {
      return;
    }
    defs_check();
    if (borrow_aborted()) {
      return;
    }
  }
  if (borrow_aborted() || !state.reachable()) {
    return;
  }
  start_step(steps.size());
  scope = block.level;
  switch (block.branch) {
    case borrow_cfg::ForwardBlock::Goto:
      for (auto& out : outs) {
        out = state;
      }
      break;
    case borrow_cfg::ForwardBlock::If:
      branch_if(*block.stmt, std::move(state), outs);
      break;
    case borrow_cfg::ForwardBlock::Loop: {
      const auto& st = *block.stmt;
      if (st.condition) {
        FullExprScope full_expr(*this);
        expression(*st.condition, state);
      }
      if (borrow_aborted() || !state.reachable()) {
        return;
      }
      state.clear_held();
      if (st.kind == Stmt::ConstFor && st.symbol >= 0) {
        auto branch = state;
        store(branch, st.symbol, st.type, Value{}, scope + 1, st.span);
        if (borrow_aborted()) {
          return;
        }
        outs[0] = std::move(branch);
        outs[1] = std::move(state);
        break;
      }
      for (auto& out : outs) {
        out = state;
      }
      break;
    }
    case borrow_cfg::ForwardBlock::Match:
      branch_match(*block.stmt, std::move(state), outs);
      break;
  }
  defs_check();
}

}  // namespace Agni::borrow_internal
