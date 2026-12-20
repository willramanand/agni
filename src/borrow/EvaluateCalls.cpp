#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "borrow/Engine.hpp"
#include "borrow/Facts.hpp"
#include "borrow/FlowState.hpp"
#include "borrow/LoanSet.hpp"
#include "borrow/Places.hpp"
#include "borrow/ReceiverViews.hpp"
#include "borrow/Work.hpp"
#include "diagnostic_rules.hpp"
#include "language/LangItems.hpp"
#include "model/Ast.hpp"
#include "model/BorrowTraits.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "syntax/Identifier.hpp"

namespace Agni::borrow_internal {

Value BorrowChecker::evaluate_call(const Expr& e, State& state) {
  struct CallScope {
    const Expr*& active;
    const Expr* previous;
    ~CallScope() { active = previous; }
  } call_scope{current_call, std::exchange(current_call, &e)};
  Value result = unknown(e.type);
  bool capture = registering_defer && registering_defer->expr.get() == &e;
  const auto effect = receiver_views && !capture
                          ? receiver_views->task_effect(e)
                          : TaskEffect::None;
  const int receiver =
      effect == TaskEffect::None ? -1 : borrowed_local(*e.args[0]);
  int spawned_task = -1;
  const auto rv =
      resolve_call_receiver_view(program, receiver_views, current_unit, e);
  const ReceiverView* arg0_view = rv.view;
  // F4: a `&mut` result `from self` may lie behind any field the view
  // reads, not only its exclusive ones: `&mut *self.ptr.add(i)` reads `ptr`
  // shared. Its view loans are all exclusive, or the result would hold no
  // `&mut` loan at all.
  const bool view_all_exclusive =
      arg0_view && e.borrow_source == 0 && e.type.contains_mutable_borrow();
  std::vector<Value> arguments;
  std::optional<Value> spawned;  // R8.3: a `Scope.start` closure argument
  LoanSet scoped_receiver_refs;
  Value returned_input;
  LoanSet more_input_refs;
  LoanSet fresh_carried;
  std::unordered_map<int, size_t> loan_param_index;
  auto record_input_loans = [&](size_t param_index, const LoanSet& refs) {
    for (const auto& ref : refs) {
      const auto [it, added] =
          loan_param_index.try_emplace(ref.loan, param_index);
      if (!added && it->second != param_index) {
        it->second = SIZE_MAX;
      }
    }
  };
  bool more_absences = false;
  bool more_can_be_empty = true;
  // `&mut` arguments into result-bearing storage, reinstated once the call
  // runs (D149).
  std::vector<std::pair<Path, const Type*>> replaced;
  Span deferred_result_argument{};
  // SA.12 (D-C314): a `T from d` store-plan result of a borrow-carrying T
  // (the old value of `*d`, as D775's `replace`); per argument its stored /
  // dest loans.
  const bool store_borrows = e.store_result && e.type.contains_borrow();
  std::vector<LoanSet> store_sources, store_dests;
  if (e.store_into) {
    store_sources.resize(e.args.size());
    store_dests.resize(e.args.size());
  }
  // D1123 (two-phase reborrow): a `&mut` local or field reborrow argument
  // is reserved while the later arguments run (a shared loan on its places:
  // reads pass, writes and
  // `&mut` borrows of them are E0202) and activated before the call (its
  // exclusive loan checked against everything live then, the later
  // arguments' loans included). Held entries: [start, own) the argument's
  // own temporaries, [own, end) the reservation.
  struct Reserved {
    size_t start, own, end;
    Value reborrow;
    std::vector<Access> places;
    Span span;
    const Expr* site;
  };
  std::vector<Reserved> reserved;
  for (size_t step = 0; step < e.args.size(); ++step) {
    // c7 slice 4: `operands_first` evaluates the arguments after the first,
    // then the first.
    const size_t argument_index = e.operands_first && e.args.size() > 1
                                      ? (step + 1) % e.args.size()
                                      : step;
    const auto& arg = e.args[argument_index];
    size_t argument_start = state.held().size();
    int source_local = -1;
    Value argument;
    // R4b b6 fix: a `&mut` field of a local ref struct (`g(c.p)`) is
    // reborrowed like a
    // `&mut` local, not moved out (a partial move).
    const Expr* reborrow_root = nullptr;
    bool through_deref = false;
    if (arg->type.form == Type::MutableReference &&
        !(arg->type.interface_reference() &&
          arg->type.element->fn_interface_once())) {
      if (arg->kind == Expr::Name) {
        reborrow_root = arg.get();
      } else if (arg->kind == Expr::Dereference && arg->is_place &&
                 arg->type.interface_reference() &&
                 arg->args[0]->kind == Expr::Name) {
        // R9: `*r` of `r: &mut &mut I` (a receiver through an `if let`
        // binding of an optional interface reference) reborrows like `r`
        // itself.
        if (arg->args[0]->link_name.Empty()) {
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
        if (base->kind == Expr::Name && base->link_name.Empty()) {
          reborrow_root = base;
        }
      }
    }
    auto reserve_receiver =
        [&](const std::vector<Access>& base_paths, bool two_phase,
            const std::vector<Access>& extra_places = {}) {
          static const std::vector<ReceiverViewEntry> whole_view{
              ReceiverViewEntry{{}, {}, true, {}}};
          const auto& entries = (argument_index == 0 && arg0_view)
                                    ? arg0_view->entries
                                    : whole_view;
          const size_t own_end = state.held().size();
          std::vector<Access> reserve_places;
          Value reservation;
          for (const auto& base_place : base_paths) {
            for (const auto& entry : entries) {
              Access fp = base_place;
              fp.path.fields.insert(fp.path.fields.end(),
                                    entry.field_indices.begin(),
                                    entry.field_indices.end());
              fp.mut = entry.exclusive || view_all_exclusive ||
                       !(argument_index == 0 && arg0_view);
              const auto taken = borrow(*arg, fp, fp.mut, state);
              if (borrow_aborted()) {
                return;
              }
              argument.references.add(taken);
              if (two_phase && fp.mut) {
                const auto reserved_ref =
                    borrow(*arg, fp, false, state, false);
                if (borrow_aborted()) {
                  return;
                }
                reservation.references.add(reserved_ref);
                fp.held_limit = argument_start;
                reserve_places.push_back(std::move(fp));
              } else if (two_phase) {
                // F4 verifier: a field the callee only reads stays shared
                // borrowed while the later arguments run (no `&mut` /
                // move).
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
            reserved.push_back(
                {argument_start, own_end, state.held().size(), argument,
                 std::move(reserve_places), arg->span, arg.get()});
          } else {
            retain(state, argument);
          }
        };
    if (reborrow_root && through_deref) {
      // D2.6 (L-OWN.3): canonicalize an implicit `&mut` place reborrow
      // through
      // `&mut` / `own` dereference (`self.conn`, `s.conn.bump()`) to `&mut
      // *place`, evaluating the base once while keeping `arg->span` and
      // receiver sites.
      const bool two_phase =
          argument_index + 1 < e.args.size() && !e.operands_first &&
          !capture && !e.store_into && !e.scoped_spawn &&
          arg->type.element && !arg->type.element->contains_borrow() &&
          !arg->type.element->contains_result();
      ReborrowHolders holders{{}, argument_start, arg->span, arg.get()};
      struct HolderScope {
        ReborrowHolders*& active;
        ReborrowHolders* previous;
        ~HolderScope() { active = previous; }
      } holder_scope{reborrow_holders,
                     std::exchange(reborrow_holders, &holders)};
      deref_carried.clear();
      const auto base_paths =
          deref_places(*arg, *arg->type.element, arg->span, state);
      if (borrow_aborted() || !state.reachable()) {
        return result;
      }
      if ((argument_index == 0 && arg0_view) || two_phase) {
        reserve_receiver(base_paths, two_phase, holders.places);
        if (borrow_aborted()) {
          return result;
        }
      } else {
        argument = borrow_places(*arg, *arg->type.element, base_paths, true,
                                 state);
        if (borrow_aborted()) {
          return result;
        }
        retain(state, argument);
      }
      if (!two_phase && step + 1 < e.args.size()) {
        for (auto place : holders.places) {
          place.held_limit = argument_start;
          const auto reserved_ref = borrow(*arg, place, true, state, false);
          if (borrow_aborted()) {
            return result;
          }
          state.hold({reserved_ref, place.certain});
        }
      }
      deref_carried.clear();
    } else if (reborrow_root) {
      auto value = expression(*arg, state, true);
      if (borrow_aborted()) {
        return result;
      }
      const bool two_phase = argument_index + 1 < e.args.size() &&
                             !e.operands_first && !capture &&
                             !e.store_into && !e.scoped_spawn &&
                             arg->kind != Expr::Dereference;
      const size_t own_end = state.held().size();
      // Review 1 (D1123): the reborrowed reference's own path (`f`, `c.p`)
      // is accessed exclusively too: a loan of the reference or of the ref
      // struct holding it (`&c`, `getn(&c)`) reads through it, so it
      // conflicts with the
      // `&mut` both before the reborrow and, for a reservation, at
      // activation.
      std::optional<Access> holder;
      if (arg->kind != Expr::Dereference) {
        std::vector<const Expr*> chain;
        for (const Expr* at = arg.get(); at->kind == Expr::Member;
             at = at->args[0].get()) {
          chain.push_back(at);
        }
        Path path{local_root(reborrow_root->symbol), {}};
        for (auto at = chain.rbegin();
             at != chain.rend() && !(*at)->union_member; ++at) {
          path.fields.push_back((*at)->field_indices[0]);
        }
        holder = Access{std::move(path), {}, true, true};
        holder->held_limit = argument_start;
        access(*holder, true, state, arg->span, arg.get());
        if (borrow_aborted()) {
          return result;
        }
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
            Access place{base_path, reference.permits,
                         exclusive && base_mut, value_refs.size() == 1};
            place.path.fields.insert(place.path.fields.end(),
                                     entry.field_indices.begin(),
                                     entry.field_indices.end());
            add_parent(place, reference.loan);
            place.ignore_local = reborrow_root->symbol;
            place.held_limit = argument_start;
            const auto taken = borrow(*arg, place, exclusive, state);
            if (borrow_aborted()) {
              return result;
            }
            reborrow.references.add(taken);
            if (two_phase && exclusive) {
              const auto reserved_ref =
                  borrow(*arg, place, false, state, false);
              if (borrow_aborted()) {
                return result;
              }
              reservation.references.add(reserved_ref);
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
        const auto taken = borrow(*arg, place, true, state);
        if (borrow_aborted()) {
          return result;
        }
        reborrow.references.add(taken);
        if (two_phase) {
          const auto reserved_ref = borrow(*arg, place, false, state, false);
          if (borrow_aborted()) {
            return result;
          }
          reservation.references.add(reserved_ref);
          places.push_back(std::move(place));
        }
      }
      if (two_phase && !places.empty()) {
        retain(state, reservation);
        if (holder) {
          places.push_back(std::move(*holder));
        }
        reserved.push_back({argument_start, own_end, state.held().size(),
                            reborrow, std::move(places), arg->span,
                            arg.get()});
      } else {
        retain(state, reborrow);
      }
      argument = std::move(reborrow);
      source_local = reborrow_root->symbol;
    } else if (argument_index == 0 && arg->kind == Expr::Borrow &&
               !arg->args.empty() && arg->args[0] &&
               !raw_deref_pointer(*arg->args[0]) &&
               (arg0_view || (arg->type.form == Type::MutableReference &&
                              autoref_two_phase(e, *arg, capture)))) {
      // F4 review: an autoref `&mut p` receiver (`p.at(p.count - 1)`,
      // `p.bump(p.count)`) is reserved while the later arguments run and
      // activated at the call, as a `&mut` local reborrow is (D1123).
      const bool two_phase = arg->type.form == Type::MutableReference &&
                             autoref_two_phase(e, *arg, capture);
      deref_carried.clear();
      const auto base_paths = places(*arg->args[0], state);
      if (borrow_aborted()) {
        return result;
      }
      reserve_receiver(base_paths, two_phase);
      if (borrow_aborted()) {
        return result;
      }
      deref_carried.clear();
    } else if (argument_index == 0 && arg0_view &&
               arg->type.form == Type::SharedReference) {
      auto value = expression(*arg, state, true);
      if (borrow_aborted()) {
        return result;
      }
      Value narrowed = unknown(arg->type);
      const LoanSet value_refs = value.references.def();
      const int ignore_sym =
          (arg->kind == Expr::Name && arg->link_name.Empty()) ? arg->symbol
                                                              : -1;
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
          const auto taken = borrow(*arg, place, false, state);
          if (borrow_aborted()) {
            return result;
          }
          narrowed.references.add(taken);
        }
      }
      retain(state, narrowed);
      argument = std::move(narrowed);
      source_local = ignore_sym;
    } else if (arg->type.interface_reference() &&
               arg->type.element->fn_interface_once() &&
               arg->kind == Expr::Name && arg->link_name.Empty()) {
      // L7.4: passing `&mut FnOnce` moves its single-call right into the
      // callee.
      argument = expression(*arg, state, true);
      if (borrow_aborted()) {
        return result;
      }
      if (state.reachable()) {
        const int id = arg->symbol;
        for (const auto& place : places(*arg, state)) {
          access(place, true, state, arg->span);
          if (borrow_aborted()) {
            return result;
          }
        }
        if (borrow_aborted()) {
          return result;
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
    if (borrow_aborted() || !state.reachable()) {
      return result;
    }
    // Callees may exercise the entire declared capability. A moved parent
    // reference cannot bypass a still-live reborrow in the caller.
    for (const auto& reference : argument.references.def()) {
      const auto& loan = loans.at(static_cast<size_t>(reference.loan));
      const auto& argument_type = reference_type(arg->type, reference.at);
      if (borrow_aborted()) {
        return result;
      }
      if (argument_type.form == Type::MutableReference) {
        if (auto parameter =
                whole_parameter(loan.path, *argument_type.element)) {
          ReplacementCall edge{e.link_name, argument_index, *parameter,
                               arg->span};
          if (!cancellation && replacement_edges.insert(edge).second) {
            function.replacement_calls.push_back(std::move(edge));
          }
        }
      }
      Access place{referent_path(loan, reference.loan), reference.permits,
                   referent_mut(loan),
                   certain_reference(argument, reference)};
      add_parent(place, reference.loan);
      // Alternatives of this one argument are mutually exclusive, not
      // simultaneous loans. Earlier arguments and all other holders remain
      // active.
      place.ignore_local = source_local;
      place.held_limit = argument_start;
      access(place, referent_mut(loan), state, arg->span);
      if (borrow_aborted()) {
        return result;
      }
      if (argument_type.form == Type::MutableReference &&
          !state.pending().empty() && effect != TaskEffect::Spawn &&
          effect != TaskEffect::Run && place.path.root.is_local() &&
          program.is_lang_item(LangItem::LocalExecutor,
                               *argument_type.element)) {
        update_registrations(state, place.path.root.symbol(),
                             Local::unknown_executor);
      }
      if (argument_type.form == Type::MutableReference &&
          generic_results.may_store_result(*argument_type.element)) {
        // The callee may overwrite the referent: a result still pending
        // under it would be lost, as with a direct store through the
        // reference (D149).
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
            fail_borrow(
                source, "E0301",
                "a result may be overwritten by the callee before it is "
                "handled or discarded",
                arg->span);
            return result;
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
            if (borrow_aborted()) {
              return result;
            }
          }
        }
      }
    }
    // R4-14 (D949): the result also carries every further listed input's
    // loans.
    if (e.borrow_sources_more &&
        std::find(e.borrow_sources_more->begin(),
                  e.borrow_sources_more->end(),
                  argument_index) != e.borrow_sources_more->end()) {
      const LoanSet arg_refs = argument.references.def();
      record_input_loans(argument_index, arg_refs);
      more_input_refs.merge(arg_refs);
      more_absences = more_absences || !argument.absences.empty();
      if (argument.references.empty()) {
        auto input = argument;
        const bool ok = available(arg->type, input);
        if (borrow_aborted()) {
          return result;
        }
        more_can_be_empty = more_can_be_empty && ok;
      }
    }
    // R8.3: S1 + the S2 hold also cover a deferred `Scope.start` (it runs
    // at the end of its block, and the closure still borrows only what
    // outlives the join). R4-5 slice 3 (D1032): the moved value's loans
    // ride on the fresh result.
    if (e.fresh_loan && argument_index == 1) {
      fresh_carried = argument.references.def();
    }
    // D1034: `list.get(i)` carries every loan the list holds (root
    // placement).
    if (e.carried_view && argument_index == 0) {
      for (const auto& reference : argument.references.def()) {
        const auto loan_path =
            loans.at(static_cast<size_t>(reference.loan)).path;
        // The receiver's borrow remembers what the list held when it was
        // taken (D745); the list local itself may be pruned right after.
        std::optional<std::vector<Reference>> held;
        if (loans.at(static_cast<size_t>(reference.loan)).shared_record) {
          held = shared_fields(reference, *arg->type.element);
        } else if (auto found = borrowed_carried.find(reference.loan);
                   found != borrowed_carried.end()) {
          held = found->second;
        } else {
          held =
              carried_references(state, loan_path, {}, *arg->type.element);
        }
        if (!held) {
          lost_carried(arg->span,
                       "the loans this list holds could not be identified; "
                       "call `get` on a list local",
                       "borrow-element",
                       loans.at(static_cast<size_t>(reference.loan)).span);
          return result;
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
      scoped_spawn_scan(argument.references.check(), arg->span,
                        spawn_own_scope);
      if (borrow_aborted()) {
        return result;
      }
      spawned = argument;
      spawned->moves.clear();
    }
    if (capture) {
      // sp6f2: sparse -> the escape summary's temporary flags decide; a hit
      // replays the per-reference scan (raising nothing = E9000).
      const bool scan = region_checks && (!h_side() || [&] {
                          const auto summary =
                              escape_of(argument.references);
                          return summary.temp_resource || summary.temp_root;
                        }());
      if (borrow_aborted()) {
        return unknown(e.type);
      }
      if (scan && h_side()) {
        defer_scan(argument.references.check(), arg->span);
        if (borrow_aborted()) {
          return unknown(e.type);
        }
        fail_borrow(
            source, "E9000",
            "internal error: the replay of a defer check raised nothing",
            arg->span);
        return unknown(e.type);
      }
      defer_scan(scan ? argument.references.check() : no_loans(),
                 arg->span);
      if (borrow_aborted()) {
        return unknown(e.type);
      }
      argument.moves.clear();
      arguments.push_back(std::move(argument));
    }
  }
  // D1123: activate the reserved reborrows, the last first (each held range
  // stays put).
  for (auto at = reserved.rbegin(); at != reserved.rend(); ++at) {
    const auto& held = state.held();
    std::vector<Held> own(held.begin() + static_cast<ptrdiff_t>(at->start),
                          held.begin() + static_cast<ptrdiff_t>(at->own));
    std::vector<Held> tail(held.begin() + static_cast<ptrdiff_t>(at->end),
                           held.end());
    state.truncate_held(at->start);
    state.append_held(tail.begin(), tail.end());
    for (auto& place : at->places) {  // the referents, then the holder path
      place.held_limit.reset();
      access(place, true, state, at->span, at->site);
      if (borrow_aborted()) {
        return result;
      }
    }
    state.truncate_held(at->start);
    state.append_held(std::make_move_iterator(own.begin()),
                      std::make_move_iterator(own.end()));
    retain(state, at->reborrow);
    state.append_held(std::make_move_iterator(tail.begin()),
                      std::make_move_iterator(tail.end()));
  }
  // R8.3 (S2): the closure's loans stay live until the scope body ends (the
  // scope joins after it), held like a deferred call's arguments at the
  // body's outermost scope; a later conflicting use of the place in the
  // body is a borrow error.
  if (spawned && !spawned->references.empty()) {
    auto& site = spawn_sites[&e];
    if (!site) {
      site = make_stmt();
    }
    Value held = std::move(*spawned);
    // One hold per call site (a loop re-runs it): unite with the earlier
    // one.
    for (const auto& action : state.deferred()) {
      if (action.site == site.get() && !action.arguments.empty()) {
        held = unite(std::move(held), action.arguments[0]);
      }
    }
    state.drop_deferred_if(
        [&](const Deferred& action) { return action.site == site.get(); });
    note_holder(held.references, RefRegions::kDeferred,
                Agni::Borrow::NoteSite::Defer);
    std::vector<Value> holding;
    holding.push_back(std::move(held));
    state.defer({site.get(), 0, std::move(holding)});
  }
  if (capture) {
    if (!replaced.empty()) {
      // It would store a result at scope exit, where nothing can handle it.
      fail_borrow_rule(
          source, diagnostic_rules::deferred_result, e.span,
          "a deferred call cannot take '&mut' to result-bearing storage",
          "defer-call",
          "A result written at scope exit cannot be checked. Call the "
          "function "
          "now and handle the new result before leaving the block.",
          {},
          {{"expression", deferred_result_argument,
            "this mutable argument may receive a result"}});
      return result;
    }
    for (const auto& argument : arguments) {
      note_holder(argument.references, RefRegions::kDeferred,
                  Agni::Borrow::NoteSite::Defer);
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
  // Position-independent: a deferred replace is checked at registration
  // too, since the scope-exit run checks nothing (a loan on a scope local
  // would dangle).
  LoanSet result_stored;
  if (e.store_into) {
    result_stored = store_call(e, store_sources, store_dests, state);
    if (borrow_aborted()) {
      return result;
    }
  }
  // A generic `from` contract (including a carried Self.Item) may
  // instantiate to a plain value. Only a result with borrow paths needs
  // loans from the argument.
  if (e.borrow_source && !capture && e.type.contains_borrow()) {
    if (!returned_origins.contains(&e) &&
        returned_origins.size() >=
            split_origin_span - 1) {  // carried_use_origin
      fail_borrow(source, "E0002",
                  "a function exceeds 2^61 returned-borrow origins", e.span);
      return result;
    }
    auto [origin, inserted] =
        returned_origins.try_emplace(&e, returned_origins.size());
    (void)inserted;
    const size_t projection = returned_projection - origin->second;
    // DF.3c slice 4 (K16c): a `from p.field` result through a reference on
    // an exclusive loan of the field takes a split origin (disjoint per
    // call).
    const bool split_call =
        (!e.borrow_field.empty() || e.borrow_carried || store_borrows) &&
        !e.fresh_loan && e.args[*e.borrow_source]->type.reference();
    std::vector<std::pair<Projection, Type::Form>> paths;
    borrow_paths(e.type, {}, paths);
    if (borrow_aborted()) {
      return result;
    }
    LoanSet returned_input_refs;
    // D770: a carried `Self.X` result is a `from self.field` with an empty
    // field path.
    const bool from_field =
        !e.borrow_field.empty() || e.borrow_carried || store_borrows;
    bool field_complete = false;
    if (from_field) {
      returned_input_refs =
          field_references(e, returned_input, state, field_complete);
      if (borrow_aborted()) {
        return result;
      }
    } else {
      returned_input_refs = returned_input.references.def();
    }
    // The callee may return the value it just stored (`return *d`, safe
    // code), so a `T from d` result also holds the loans stored into `*d`,
    // not only the old ones.
    if (store_borrows) {
      returned_input_refs.merge(result_stored);
    }
    record_input_loans(*e.borrow_source, returned_input_refs);
    returned_input_refs.merge(more_input_refs);
    std::optional<DefaultUnionOrigin> default_union_info;
    if (e.borrow_sources_more && !e.borrow_sources_more->empty() &&
        receiver_views) {
      const auto [callee_unit, callee] = receiver_views->callee(e);
      if (callee && callee->borrow_from.empty() &&
          callee->result.contains_borrow() && !callee->closure &&
          callee->borrow_sources_more &&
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
            if (ValidIdentifier(callee->parameters[i].name)) {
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
        e.moves_opaque_inputs &&
        (e.type.borrow_parameter() || e.type.reference());
    for (const auto& reference : returned_input_refs) {
      if (moved_inputs) {
        result.references.add(reference);
        continue;
      }
      // Copy the loan before borrow() can grow and reallocate the loan
      // table.
      const auto loan = loans.at(static_cast<size_t>(reference.loan));
      Access place{referent_path(loan, reference.loan), reference.permits,
                   referent_mut(loan),
                   returned_input_refs.size() == 1 &&
                       returned_input.absences.empty() && !more_absences};
      add_parent(place, reference.loan);
      const size_t at_origin = split_call && referent_mut(loan)
                                   ? split_projection - origin->second
                                   : projection;
      if (std::find(place.path.fields.begin(), place.path.fields.end(),
                    at_origin) != place.path.fields.end()) {
        lost_loop_origin(e.span, loan.span, true);
        return result;
      }
      const size_t tail_origin =
          e.fresh_loan ? fresh_origin + origin->second : at_origin;
      if (e.fresh_loan) {
        place.mut = true;
      }
      // R4b b7: a `from p.field` result borrows what the field carries, not
      // the argument's own loan, so the output's conflict check ignores
      // that loan (a
      // `&R` parameter's reborrow `self` overlaps its carried loans'
      // paths); the result's permits stay without it, so it does not keep
      // the argument live.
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
            if (borrow_aborted()) {
              return result;
            }
            continue;
          }
          if (borrow_aborted()) {
            return result;
          }
          exclusive = false;
        }
        place.path.fields.resize(base_fields);
        checked.path.fields.resize(checked_base);
        place.path.fields.push_back(tail_origin);
        checked.path.fields.push_back(tail_origin);
        if (!e.fresh_loan && !at.empty()) {
          place.path.fields.insert(place.path.fields.end(), at.begin(),
                                   at.end());
          checked.path.fields.insert(checked.path.fields.end(), at.begin(),
                                     at.end());
        }
        if (from_field) {
          if (split_call && !store_borrows &&
              kind == Type::MutableReference && referent_mut(loan)) {
            if (const auto site_it = identities.find(&e);
                site_it != identities.end()) {
              if (const auto own = site_it->second.find({place.path, true});
                  own != site_it->second.end()) {
                checked.permits.insert(own->second);
              }
            }
          }
          access(checked, exclusive, state, e.span, &e);
          if (borrow_aborted()) {
            return result;
          }
        }
        auto output = borrow(e, place, exclusive, state, !from_field);
        if (borrow_aborted()) {
          return unknown(e.type);
        }
        output.at = at;
        if (default_union_info) {
          std::string source_param;
          if (const auto src_it = loan_param_index.find(reference.loan);
              src_it != loan_param_index.end() &&
              src_it->second != SIZE_MAX) {
            const auto [callee_u, callee_fn] = receiver_views->callee(e);
            (void)callee_u;
            if (callee_fn &&
                src_it->second < callee_fn->parameters.size() &&
                ValidIdentifier(
                    callee_fn->parameters[src_it->second].name)) {
              source_param = callee_fn->parameters[src_it->second].name;
            }
          }
          auto [union_slot, union_inserted] =
              default_union_loans.try_emplace(output.loan,
                                              *default_union_info);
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
            e.type.element->form == Type::Named &&
            e.type.element->ref_struct() &&
            !e.type.element->contains_mutable_borrow() && !e.carried_view) {
          loans.at(static_cast<size_t>(output.loan)).shared_record = true;
        }
        result.references.add(output);
      }
    }
    // R4-5 slice 3 (D1031 / D1032): a sealed create's fresh referent is no
    // tracked place, so the loans the moved value carries sit on the result
    // at the carried position {result position, carried_loans, value
    // position..}: they stay live (and escape-checked) as long as the
    // result, and `*r` reads them back.
    if (e.fresh_loan) {
      for (const auto& [at, kind] : paths) {
        if (kind != Type::MutableReference) {
          continue;
        }
        for (auto carried : fresh_carried) {
          Projection position = at;
          position.push_back(carried_loans);
          position.insert(position.end(), carried.at.begin(),
                          carried.at.end());
          carried.at = std::move(position);
          result.references.add(carried);
        }
      }
    }
    // D1034: a `get` result's referent (a list element) carries the list's
    // loans, each at every borrow position of the element (the list is
    // opaque: which element holds which loan is unknown).
    if (e.carried_view) {
      for (const auto& [at, kind] : paths) {
        const auto& ref_t = reference_type(e.type, at);
        if (borrow_aborted()) {
          return result;
        }
        const Type& element = *ref_t.element;
        std::vector<std::pair<Projection, Type::Form>> inside;
        borrow_paths(element, {}, inside);
        if (borrow_aborted()) {
          return result;
        }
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
    if (returned_input_refs.empty() && more_can_be_empty &&
        state.reachable() &&
        (field_complete ||
         (returned_input.references.empty() &&
          available(e.args[*e.borrow_source]->type, returned_input)))) {
      if (borrow_aborted()) {
        return result;
      }
      for (const auto& [at, kind] : paths) {
        const auto& leaf = reference_type(e.type, at);
        if (borrow_aborted()) {
          return result;
        }
        // An opaque ref parameter can instantiate to a plain value
        // or a static view. Neither supplies an exclusive loan.
        if (!leaf.borrow_parameter() &&
            (kind != Type::SharedReference || !static_text_result(leaf))) {
          continue;
        }
        const Access text{
            {global_root(static_text_name), {}}, {}, false, true};
        auto output = borrow(e, text, false, state);
        if (borrow_aborted()) {
          return result;
        }
        output.at = at;
        result.references.add(output);
      }
    }
    if (policy.m_Fault == Agni::Borrow::Fault::Lost) {
      result.references = {};  // test hook: the result's loans are lost
    }
    if (borrow_aborted()) {
      return result;
    }
    const bool was_reachable = state.reachable();
    unsigned missing = 0;
    const bool exists = available(e.type, result, {}, &missing);
    if (borrow_aborted()) {
      return result;
    }
    // F3: a borrowed result with no loan is an impossible value, so the
    // path ends. Reached from a live local (a borrow-carrying one, or
    // `&x`), that means its loans were lost (a missed referent, a wrong
    // prune, a receiver view too narrow for the result, F4): ending the
    // path here would silently stop checking the rest of the body, so it is
    // an internal error instead. F4 review: a variant whose borrowed
    // payload lost its loans (`Optional<&T>`'s some, a ref enum's) is
    // pruned the same way, leaving its branch unchecked. An input with no
    // loan at all (`pass(o)` of a null `o`), or a `&mut` payload with no
    // `&mut` input
    // (`Context.from_waker(&w)`'s `hook`), is the precise case, not a loss.
    const auto input_mut = [&] {
      const auto mut_loan = [&](const Reference& reference) {
        return referent_mut(loans.at(static_cast<size_t>(reference.loan)));
      };
      if (field_complete) {
        // Use the selected inputs before result construction. A lost
        // mutable result must still fail even after its loans vanish.
        return std::any_of(returned_input_refs.begin(),
                           returned_input_refs.end(), mut_loan);
      }
      const LoanSet input_refs = returned_input.references.def();
      return std::any_of(input_refs.begin(), input_refs.end(), mut_loan) ||
             std::any_of(more_input_refs.begin(), more_input_refs.end(),
                         mut_loan);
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
        fail_borrow(source, "E9000",
                    "internal error: borrowed result of a call through '" +
                        root->text + "' has no loan" +
                        (exists ? " in one of its variants" : "") +
                        " in '" + function.name +
                        "' (the rest of the body would go unchecked)",
                    e.span);
        return result;
      }
    }
    state.set_reachable(exists);
    refresh_presence(result, e.type);
    filter_results(result);
  } else if (!e.borrow_source && !capture && !e.store_result &&
             e.type.contains_borrow() && state.reachable()) {
    // RF1.c (D1029): a borrowed result with no borrowed input holds only
    // static data (the callee's verify_return, D776): a shared static-text
    // loan, so a bound `Slice<u8>` result is a live reference.
    std::vector<std::pair<Projection, Type::Form>> paths;
    borrow_paths(e.type, {}, paths);
    if (borrow_aborted()) {
      return result;
    }
    const Access text{{global_root(static_text_name), {}}, {}, false, true};
    for (const auto& [at, kind] : paths) {
      if (kind == Type::MutableReference) {
        continue;
      }
      auto output = borrow(e, text, false, state);
      if (borrow_aborted()) {
        return result;
      }
      output.at = at;
      result.references.add(output);
    }
  }
  return result;
}

}  // namespace Agni::borrow_internal
