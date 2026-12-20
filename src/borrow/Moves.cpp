#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "borrow/Cfg.hpp"
#include "borrow/Engine.hpp"
#include "borrow/Facts.hpp"
#include "borrow/FlowState.hpp"
#include "borrow/LoanSet.hpp"
#include "borrow/Places.hpp"
#include "borrow/Work.hpp"
#include "diagnostic_rules.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni::borrow_internal {

void BorrowChecker::check_moved(const Path& path, const State& state,
                                bool overwrite, Span span) const {
  const auto* local = moved_owner(state, path);
  if (!local || local->moved_fields.empty()) {
    return;
  }
  // Lookups, not a scan (R4a.8 security review: n moved fields x n accesses was
  // quadratic and off the meter): the moved prefixes of `path` are exact
  // entries, one probe per prefix length (shortest first, the order a sorted
  // scan met them); the moved paths below `path` start at its lower bound.
  const auto& moved_fields = local->moved_fields;
  Projection prefix;
  prefix.reserve(path.fields.size());
  for (size_t length = 0; length <= path.fields.size(); ++length) {
    if (length > 0) {
      prefix.push_back(path.fields[length - 1]);
    }
    const auto moved = moved_at(moved_fields, prefix);
    if (moved == moved_fields.end() || moved->path != prefix ||
        (overwrite && length == path.fields.size())) {
      continue;
    }
    const auto message =
        "field '" + field_name(local->type, moved->path) + "'" +
        (moved->certain ? " was moved" : " may have been moved") +
        (overwrite ? "; reinitialise the field as a whole" : "");
    if (!moved->certain) {
      path_move(span, moved->span, message, true, overwrite);
      return;
    }
    fail_moved("E0201", message, span, moved->span);
    return;
  }
  if (overwrite) {
    return;
  }
  const auto below = moved_at(moved_fields, path.fields);
  if (below != moved_fields.end() && prefix_of(path.fields, below->path)) {
    fail_moved(
        "E0206",
        std::string(below->certain ? "value is partially moved: field '"
                                   : "value may be partially moved: field '") +
            field_name(local->type, below->path) + "'" +
            (below->certain ? " was moved" : " may have been moved") +
            "; reinitialise it before using the whole value",
        span, below->span);
  }
}

std::string BorrowChecker::field_name(const Type& type,
                                      const Projection& path) const {
  std::string out;
  const Type* current =
      type.reference() ? &*type.element : &type;  // a referent's holes
  for (size_t index : path) {
    auto found = program.structures->find(current->name);
    if (found == program.structures->end() ||
        index >= found->second->fields.size()) {
      return out.empty() ? "?" : out;
    }
    const auto& field = found->second->fields[index];
    out += (out.empty() ? "" : ".") + field.name;
    current = &field.type;
  }
  return out;
}

std::vector<Access> BorrowChecker::place_paths(const Expr& e, State& state,
                                               bool overwrite) {
  switch (e.kind) {
    case Expr::Name:
      if (!e.link_name.Empty()) {
        return {{{global_root(e.link_name), {}}, {}, false, true}};
      }
      if (e.symbol < 0) {
        return {};
      }
      if (const auto* local = state.local(e.symbol)) {
        if (!overwrite && local->status != Local::Ready) {
          fail_local_moved(*local, "place was moved", e.span);
          return {};
        }
      }
      state.touch(e.symbol);  // a read can be the holder's last (prune)
      touch_referents(state, e.symbol);
      return {{{local_root(e.symbol), {}}, {}, e.mutable_place, true}};
    case Expr::Member: {
      auto result = place_paths(*e.args[0], state);
      if (borrow_aborted()) {
        return {};
      }
      if (e.union_member) {
        return result;  // H3.1b3: c union members overlap -> the place is the
                        // union
      }
      for (auto& path : result) {
        path.path.fields.push_back(e.field_indices[0]);
      }
      return result;
    }
    case Expr::Dereference: {
      if (e.args[0]->type.form == Type::Owner) {
        auto result = place_paths(*e.args[0], state);
        if (borrow_aborted()) {
          return {};
        }
        for (auto& path : result) {
          path.handle_read = true;
          access(path, false, state, e.span);
          if (borrow_aborted()) {
            return {};
          }
          path.handle_read = false;
          path.path.fields.push_back(owner_deref);
          path.mut = e.mutable_place;
        }
        return result;
      }
      return deref_places(*e.args[0], e.type, e.span, state);
    }
    case Expr::Index: {
      // Element writes and reads conservatively access the whole array or slice
      // referent. The base address is computed before the index, so the base
      // must stay unchanged while the index runs: hold a shared reservation on
      // every base path meanwhile.
      auto result = place_paths(*e.args[0], state);
      if (borrow_aborted()) {
        return {};
      }
      // Pop exactly what was pushed: an outer expression may hold an equal
      // entry.
      const size_t before = state.held().size();
      for (const auto& path : result) {
        const auto reserved = borrow(e, path, false, state);
        if (borrow_aborted()) {
          return {};
        }
        state.hold({reserved, path.certain});
      }
      expression(*e.args[1], state);
      if (borrow_aborted()) {
        return {};
      }
      if (state.reachable()) {
        state.truncate_held(before);
        // PF1.b: the index's prune cleared the root's touch, but a borrowed
        // element read visits the base after the index (borrow_cfg index_last),
        // so this read can be the base's last use: touch it again for the prune
        // at the Index point.
        const int root = borrow_cfg::chain_root(*e.args[0]);
        if (root >= 0) {
          state.touch(root);
          touch_referents(state, root);
        }
      }
      for (auto& path : result) {
        path.mut = path.mut && e.mutable_place;
      }
      return result;
    }
    case Expr::Temporary: {
      auto value = expression(*e.args[0], state);
      if (borrow_aborted()) {
        return {};
      }
      const Root root = local_root(e.symbol);
      if (temporary_roots.insert(root).second) {
        ++scope_version;
      }
      if (e.type.needs_cleanup() && temporary_resources.insert(root).second) {
        ++scope_version;
      }
      if (!active_full_exprs.empty()) {
        temporary_full_expr[root] = active_full_exprs.back();
      }
      store(state, e.symbol, e.type, std::move(value), scope, e.span, true);
      if (borrow_aborted()) {
        return {};
      }
      return {{{root, {}}, {}, true, true}};
    }
    default:
      fail_borrow_rule(
          source, diagnostic_rules::place_origin, e.span,
          "place provenance could not be established", "locate-place",
          "Bind the owner to a local before borrowing it.", {},
          {{"expression", e.span, "no tracked storage for this expression"}});
      return {};
  }
}

std::vector<Access> BorrowChecker::deref_places(const Expr& pointer_expr,
                                                const Type& referent_type,
                                                Span span, State& state) {
  auto value = expression(pointer_expr, state, true);
  if (borrow_aborted()) {
    return {};
  }
  std::vector<Access> result;
  // D1031: `*r` names only the pointer's own loans, not those its referent
  // carries.
  LoanSet value_refs;
  for (const auto& reference : value.references.def()) {
    if (reference.at.empty() || reference.at[0] != carried_loans) {
      value_refs.insert(reference);
    }
  }
  for (const auto& reference : value_refs) {
    const auto& loan = loans.at(static_cast<size_t>(reference.loan));
    result.push_back(
        {referent_path(loan, reference.loan), reference.permits,
         pointer_expr.type.form == Type::MutableReference && referent_mut(loan),
         value_refs.size() == 1});
    add_parent(result.back(), reference.loan);
    if (loan.shared_record && referent_type.ref_struct()) {
      deref_carried.emplace_back(result.back().path,
                                 shared_fields(reference, referent_type));
    }
  }
  if (!state.reachable()) {
    return {};
  }
  if (pointer_expr.type.pointer()) {
    // `*p` on a raw pointer (unsafe, H2.1c): an untracked place, no loan path
    // (spec 15 rule 4: validity is the unsafe block's contract; A6 / D585).
    return {};
  }
  if (result.empty()) {
    fail_borrow_rule(source, diagnostic_rules::dereference_origin, span,
                     "dereference provenance could not be established",
                     "dereference",
                     "Dereference a reference with one known source.", {},
                     {{"expression", pointer_expr.span,
                       "no tracked referent for this reference"}});
    return {};
  }
  // D1031: the loans a fresh referent carries, for the value read / reborrow of
  // this place (fresh_carried_at).
  std::vector<Reference> carried;
  for (const auto& reference : value.references.def()) {
    if (!reference.at.empty() && reference.at[0] == carried_loans) {
      auto inner = reference;
      inner.at.erase(inner.at.begin());
      carried.push_back(std::move(inner));
    }
  }
  for (const auto& place : result) {
    if (!carried.empty() ||
        (!place.path.fields.empty() && fresh_field(place.path.fields.back()))) {
      deref_carried.emplace_back(place.path, carried);
    }
  }
  return result;
}

Value BorrowChecker::borrow_places(const Expr& point, const Type& referent_type,
                                   const std::vector<Access>& paths, bool mut,
                                   State& state) {
  Value value;
  for (auto place : paths) {
    std::optional<std::vector<Reference>> carried;
    if (referent_type.contains_borrow()) {
      // R4b b7 (D745): `&t` of a ref struct also depends on the loans t carries
      // (its permits + parents), so they stay live while the reference is.
      carried = carried_references(state, place.path, {}, referent_type);
      if (!carried) {
        lost_carried(
            point.span,
            "the loans this ref struct carries could not be identified",
            "borrow-record");
        return value;
      }
      for (const auto& reference : *carried) {
        place.permits.merge(reference.permits);
        add_parent(place, reference.loan);
      }
      // HX1.2 (D1000): the reference reaches through those loans (reads, and
      // writes for `&mut t`), so a reborrow through a field (`&mut *t.f`) that
      // is still live conflicts.
      carried_access(*carried, mut, state, point.span);
      if (borrow_aborted()) {
        return value;
      }
    }
    auto reference = borrow(point, place, mut, state);
    if (borrow_aborted()) {
      return value;
    }
    if (carried) {
      // t may die right after (its references pruned): the loan remembers them
      // for a `from p.field` result (the union over every pass through here).
      auto& slot = borrowed_carried[reference.loan];
      for (const auto& inner : *carried) {
        if (std::find(slot.begin(), slot.end(), inner) == slot.end()) {
          slot.push_back(inner);
        }
      }
      // A shared borrow of an exclusive reference also prevents writes through
      // the original handle until the shared borrow's last use.
      if (!mut && referent_type.form == Type::MutableReference) {
        for (const auto& inner : *carried) {
          if (!inner.at.empty()) {
            continue;
          }
          const auto& parent = loans.at(static_cast<size_t>(inner.loan));
          Access target{referent_path(parent, inner.loan), inner.permits, false,
                        carried->size() == 1};
          add_parent(target, inner.loan);
          auto held = borrow(point, target, false, state);
          if (borrow_aborted()) {
            return value;
          }
          held.at.push_back(carried_loans);
          value.references.add(held);
        }
      }
      // D1031: a reborrow of a fresh arena place (`&mut *r`) carries the
      // referent's loans itself, as `r` did: they stay live while it is.
      if (recorded_carried(place.path.root, place.path.fields) ||
          std::any_of(place.path.fields.begin(), place.path.fields.end(),
                      fresh_field)) {
        for (auto inner : *carried) {
          inner.at.insert(inner.at.begin(), carried_loans);
          value.references.add(inner);
        }
      }
    }
    value.references.add(reference);
  }
  return value;
}

bool BorrowChecker::narrows_local(const Expr& right, int id) {
  const Expr* view = &right;
  if (view->kind != Expr::Subslice ||
      view->type.form != Type::MutableReference) {
    return false;
  }
  do {
    const auto& base = *view->args[0];
    if (base.kind != Expr::Dereference) {
      return false;
    }
    view = base.args[0].get();
  } while (view->kind == Expr::Subslice);
  return view->kind == Expr::Move && view->args[0]->kind == Expr::Name &&
         view->args[0]->symbol == id;
}

Value BorrowChecker::subslice(const Expr& e, State& state) {
  const Expr& base = *e.args[0];
  const Expr* view =
      base.kind == Expr::Dereference && base.args[0]->type.reference()
          ? base.args[0].get()
          : nullptr;
  // A shared view is freely copyable and a consumed view (`(move m)`, a call
  // result) has no other user: the subview carries the operand's loans instead
  // of a new reborrow.
  const bool inherit =
      view && (view->type.form == Type::SharedReference || !view->is_place);
  Value operand;
  std::vector<Access> paths;
  std::vector<Held> reservations;
  if (inherit) {
    operand = expression(*view, state, true);
    if (borrow_aborted()) {
      return unknown(e.type);
    }
    const LoanSet operand_refs = operand.references.def();
    for (const auto& reference : operand_refs) {
      reservations.push_back({reference, operand_refs.size() == 1});
    }
  } else {
    paths = places(base, state);
    if (borrow_aborted()) {
      return unknown(e.type);
    }
    for (const auto& path : paths) {
      const auto reserved = borrow(e, path, false, state);
      if (borrow_aborted()) {
        return unknown(e.type);
      }
      reservations.push_back({reserved, path.certain});
    }
  }
  if (!state.reachable()) {
    return unknown(e.type);
  }
  // Pop exactly what was pushed: an outer argument or index may hold an equal
  // entry.
  const size_t before = state.held().size();
  state.append_held(reservations.begin(), reservations.end());
  expression(*e.args[1], state);
  if (borrow_aborted()) {
    return unknown(e.type);
  }
  if (state.reachable() && e.args.size() > 2) {
    expression(*e.args[2], state);
    if (borrow_aborted()) {
      return unknown(e.type);
    }
  }
  if (!state.reachable()) {
    return unknown(e.type);
  }
  state.truncate_held(before);
  if (inherit) {
    Value result;
    result.references = operand.references;
    return result;
  }
  Value result;
  for (const auto& path : paths) {
    const auto taken =
        borrow(e, path, e.type.form == Type::MutableReference, state);
    if (borrow_aborted()) {
      return result;
    }
    result.references.add(taken);
  }
  return result;
}

Value BorrowChecker::scrutinee_value(const Expr& arg, State& state) {
  if (arg.kind != Expr::Name || arg.type.form != Type::MutableReference) {
    return expression(arg, state);
  }
  const size_t held = state.held().size();
  auto parent = expression(arg, state, true);
  if (borrow_aborted()) {
    return unknown(arg.type);
  }
  auto result = unknown(arg.type);
  const LoanSet parent_refs = parent.references.def();
  for (const auto& reference : parent_refs) {
    const auto loan = loans.at(static_cast<size_t>(reference.loan));
    Access place{referent_path(loan, reference.loan), reference.permits,
                 referent_mut(loan), parent_refs.size() == 1};
    add_parent(place, reference.loan);
    place.ignore_local = arg.symbol;
    place.held_limit = held;
    const auto taken = borrow(arg, place, true, state);
    if (borrow_aborted()) {
      return result;
    }
    result.references.add(taken);
  }
  retain(state, result);
  return result;
}

void BorrowChecker::freeze_guards(const Expr& e, const Value& scrutinee) {
  if (e.args[0]->type.form != Type::MutableReference) {
    return;
  }
  for (const auto& arm : e.arms) {
    if (!arm->guard) {
      continue;
    }
    auto& paths = guard_frozen[arm.get()];
    for (const auto& reference : scrutinee.references.def()) {
      const auto& path = loans.at(static_cast<size_t>(reference.loan)).path;
      if (std::find(paths.begin(), paths.end(), path) == paths.end()) {
        paths.push_back(path);
      }
    }
  }
}

void BorrowChecker::guard_expression(const MatchArm& arm, State& state) {
  const size_t held = state.held().size();
  if (const auto found = guard_frozen.find(&arm); found != guard_frozen.end()) {
    Value frozen;
    for (const auto& path : found->second) {
      const auto taken = borrow(*arm.guard, Access{path, {}, false, true},
                                false, state, false);
      if (borrow_aborted()) {
        return;
      }
      frozen.references.add(taken);
    }
    retain(state, frozen);
  }
  // E0313 forbids moving even an unrelated local anywhere inside a
  // guard. Preserve the outer context when a guard contains a match.
  struct GuardScope {
    bool& active;
    bool previous;
    ~GuardScope() { active = previous; }
  } guard_scope{checking_guard, std::exchange(checking_guard, true)};
  FullExprScope full_expr(*this);
  expression(*arm.guard, state);
  if (borrow_aborted()) {
    return;
  }
  if (state.held().size() > held) {
    state.truncate_held(held);
  }
}

Value BorrowChecker::match_payload(const Expr& e, const MatchArm& arm,
                                   size_t index, const Value& scrutinee,
                                   State& state) {
  Projection proj;
  if (!arm.is_struct_pattern) {
    proj.push_back(arm.variant_index);
  }
  if (index < arm.field_paths.size()) {
    // A nested variant step is the variant's projection (an enum payload is [v,
    // i]).
    for (const size_t step : arm.field_paths[index]) {
      proj.push_back(step & ~MatchArm::match_variant_step);
    }
  } else {
    proj.push_back(arm.field_indices[index]);
  }
  if (!e.args[0]->type.reference()) {
    return projection(scrutinee, proj, arm.types[index]);
  }
  return borrowed_payload(*e.args[0], scrutinee, proj, arm.types[index], state);
}

Value BorrowChecker::borrowed_payload(const Expr& arg, const Value& scrutinee,
                                      const Projection& suffix,
                                      const Type& type, State& state) {
  auto result = unknown(type);
  const LoanSet scrutinee_refs = scrutinee.references.def();
  for (const auto& reference : scrutinee_refs) {
    const auto loan = loans.at(static_cast<size_t>(reference.loan));
    Access place{referent_path(loan, reference.loan), reference.permits,
                 referent_mut(loan), scrutinee_refs.size() == 1};
    add_parent(place, reference.loan);
    place.path.fields.insert(place.path.fields.end(), suffix.begin(),
                             suffix.end());
    const auto taken =
        borrow(arg, place, type.form == Type::MutableReference, state);
    if (borrow_aborted()) {
      return result;
    }
    result.references.add(taken);
  }
  return result;
}

void BorrowChecker::move_field(const Expr& e, const Value& moved_value,
                               State& state) {
  SiteScope site_scope(Site::version);
  Projection path;
  const Expr* at = e.args[0].get();
  bool through = false;
  size_t hops = 0;
  for (; at->kind == Expr::Member || at->kind == Expr::Dereference;
       at = at->args[0].get()) {
    const auto& base = at->args[0]->type;
    if (at->kind == Expr::Dereference || base.reference()) {
      if (!base.reference()) {
        break;
      }
      if (base.form != Type::MutableReference) {
        fail_borrow(
            source, "E0206",
            "cannot move a field out through a shared reference (only a "
            "`&mut` place restored before every exit may move)",
            e.span);
        return;
      }
      through = true;
      ++hops;
      if (at->kind == Expr::Dereference) {
        continue;
      }
    }
    const Type& owner = base.reference() ? *base.element : base;
    auto found = owner.form == Type::Owner
                     ? program.structures->end()
                     : program.structures->find(owner.name);
    if (found == program.structures->end()) {
      fail_borrow(
          source, "E0901",
          "partial moves through references or owned allocations are not "
          "implemented",
          e.span);
      return;
    }
    const bool destructuring = at->args[0]->kind == Expr::Name &&
                               destructured.contains(at->args[0]->symbol);
    if (found->second->has_destructor() && !destructuring) {
      fail_borrow(
          source, "E0206",
          "cannot move a field out of '" + found->second->name +
              "': it has a custom destructor (move the whole value instead)",
          e.span);
      return;
    }
    path.push_back(at->field_indices[0]);
  }
  if (at->kind == Expr::Name && !at->link_name.Empty()) {
    fail_borrow(source, "E0205",
                "a static is never moved out; borrow it with `&`", e.span);
    return;
  }
  if (at->kind != Expr::Name) {
    fail_borrow(source, "E0901",
                "partial moves of noncopyable places are not implemented",
                e.span);
    return;
  }
  std::reverse(path.begin(), path.end());
  if (through && restore_place != nullptr &&
      same_place(*e.args[0], *restore_place)) {
    move_restore(e, *at, moved_value, state);
    return;
  }
  if (through) {
    // K16a: the hole is recorded below, in the `&mut` parameter local's moved
    // fields.
    move_out(e, *at, hops, path, moved_value, state);
    if (borrow_aborted()) {
      return;
    }
  } else {
    for (const auto& place : places(*e.args[0], state)) {
      if (borrow_aborted()) {
        return;
      }
      access(place, true, state, e.span);
      if (borrow_aborted()) {
        return;
      }
    }
    if (borrow_aborted()) {
      return;
    }
  }
  if (!state.reachable() || !state.has_local(at->symbol)) {
    return;
  }
  auto& moved = state.local_mut(at->symbol).moved_fields;
  auto slot = moved_at(moved, path);
  // The insert shifts every later entry: charged, so moves in reverse field
  // order stay within the work budget (R4a.8 security review). A path already
  // moved is replaced in place (nothing shifts): 1 unit.
  const bool replaces = slot != moved.end() && slot->path == path;
  charge(1 + (replaces ? 0 : static_cast<uint64_t>(moved.end() - slot)));
  record_move(source, e.span, e.args[0]->span);  // R3d.5 facts hook (D260)
  if (replaces) {
    *slot = {std::move(path), true, e.span};
  } else {
    moved.insert(slot, {std::move(path), true, e.span});
  }
}

void BorrowChecker::move_restore(const Expr& e, const Expr& root,
                                 const Value& moved, State& state) {
  if (restore_place == nullptr || restore_moved ||
      !same_place(*e.args[0], *restore_place)) {
    fail_borrow_rule(
        source, diagnostic_rules::move_restore, e.span,
        "a field moves out through a reference only when the same statement "
        "stores it back (`self.f = (move self.f).slice(1, n)`)",
        "move-field",
        "The checker cannot prove the field will be restored. Assign the new "
        "value back to the same field in this statement.",
        diagnostic_place(&root, root.span),
        {{"expression", e.args[0]->span,
          "this field is reached through a reference"}});
    return;
  }
  if (borrow_cfg::may_need_cleanup(e.type)) {
    fail_borrow(
        source, "E0206",
        "cannot move a field that needs cleanup out through a reference (take "
        "it with `memory::replace`)",
        e.span);
    return;
  }
  size_t uses = 0;
  if (!restorable_value(*restore_value, root.symbol, uses) || uses != 1) {
    fail_borrow(
        source, "E0201",
        "the moved place is unreadable until the store restores it: the value "
        "may name its root only inside the `move`, without `match` or `try` "
        "(read what you need before the statement)",
        e.span);
    return;
  }
  // The store's places (evaluated before the value; the root may be dead by
  // now): every loan into the place still live at the move conflicts, also one
  // last used before the store (`let s = &self.f; self.f = (move
  // self.f).g(s.len())`).
  for (const auto& place : *restore_targets) {
    access(place, true, state, e.span);
    if (borrow_aborted()) {
      return;
    }
  }
  // The moved value takes over what the field's references reach: a live
  // reborrow through them (`let s = self.f.slice(0, 1)`, rooted at the carried
  // loan, not below the field) conflicts like a use of `*self.f` (the
  // Dereference place rule).
  const LoanSet moved_refs = moved.references.def();
  for (const auto& reference : moved_refs) {
    const auto& loan = loans.at(static_cast<size_t>(reference.loan));
    Access place{referent_path(loan, reference.loan), reference.permits,
                 referent_mut(loan), moved_refs.size() == 1};
    add_parent(place, reference.loan);
    access(place, referent_mut(loan), state, e.span);
    if (borrow_aborted()) {
      return;
    }
  }
  restore_moved = true;
}

void BorrowChecker::move_out(const Expr& e, const Expr& root, size_t hops,
                             const Projection& path, const Value& moved,
                             State& state) {
  const bool parameter =
      root.kind == Expr::Name && root.link_name.Empty() &&
      root.type.form == Type::MutableReference &&
      std::any_of(function.parameters.begin(), function.parameters.end(),
                  [&](const auto& p) { return p.symbol == root.symbol; });
  if (!parameter || hops != 1 || path.empty()) {
    fail_borrow_rule(
        source, diagnostic_rules::indirect_move, e.span,
        "a field moves out through a reference only from a `&mut` parameter's "
        "referent (one reference deep), or when the same statement stores it "
        "back (`self.f = (move self.f).slice(1, n)`)",
        "move-field",
        "The checker needs a direct, restorable path. Pass the record as a "
        "mutable parameter and restore the field before returning.",
        diagnostic_place(&root, root.span),
        {{"expression", e.args[0]->span,
          "the moved place uses this indirect path"}});
    return;
  }
  if (borrow_cfg::may_need_cleanup(e.type)) {
    fail_borrow(
        source, "E0206",
        "cannot move a field that needs cleanup out through a reference (take "
        "it with `memory::replace`)",
        e.span);
    return;
  }
  // DF.3c slice 4: liveness prunes a dead local's references, so a present
  // (`terminal`)
  // `&mut` parameter with an empty RefSet is not used after this move: its
  // loans are already dead and the hole can never be restored before the exit
  // (E0206 ahead of the "reference liveness" E0902 that re-reading `self` for
  // the moved place would raise).
  if (const auto* local = state.local(root.symbol);
      local && local->value.terminal && local->value.references.empty()) {
    std::string message = "field of '*";
    message += root.text;
    message += "' moves out here but '";
    message += root.text;
    message +=
        "' is not used again, so the field is never restored before the exit "
        "(store it back first)";
    fail_borrow(source, "E0206", message, e.span);
    return;
  }
  const auto accessed = places(*e.args[0], state);
  if (borrow_aborted()) {
    return;
  }
  for (const auto& place : accessed) {
    if (place.path.root != Root::parameter(root.symbol) ||
        place.path.fields != path) {
      // The place no longer designates the caller's referent (a reassigned `var
      // a: &mut It`, or any other provenance), whose holes alone check_holes
      // tracks.
      std::string message = "cannot move a field out through '";
      message += root.text;
      message +=
          "': it may not designate the incoming referent (e.g. after a "
          "reassignment); move out only through the incoming reference, or "
          "take it with `memory::replace`";
      fail_borrow(source, "E0206", message, e.span);
      return;
    }
    access(place, true, state, e.span);
    if (borrow_aborted()) {
      return;
    }
  }
  // As move_restore: a live reborrow through the field's references conflicts.
  const LoanSet moved_refs = moved.references.def();
  for (const auto& reference : moved_refs) {
    const auto& loan = loans.at(static_cast<size_t>(reference.loan));
    Access place{referent_path(loan, reference.loan), reference.permits,
                 referent_mut(loan), moved_refs.size() == 1};
    add_parent(place, reference.loan);
    access(place, referent_mut(loan), state, e.span);
    if (borrow_aborted()) {
      return;
    }
  }
}

bool BorrowChecker::moved_out(const State& state, const Path& target) {
  const Local* owner = local_find(state, target);
  if (!owner && target.root.is_parameter()) {
    owner = moved_owner(state, target);
    if (owner) {
      owner = state.local(target.root.symbol());
    }
  }
  if (!owner) {
    return false;
  }
  const auto found = moved_at(owner->moved_fields, target.fields);
  return found != owner->moved_fields.end() && found->path == target.fields &&
         found->certain;
}

void BorrowChecker::restore_hole(State& state, const Path& target) {
  if (!target.root.is_parameter() || !moved_owner(state, target)) {
    return;
  }
  auto& holes = state.local_mut(target.root.symbol()).moved_fields;
  const auto first = moved_at(holes, target.fields);
  auto last = first;
  while (last != holes.end() && prefix_of(target.fields, last->path)) {
    ++last;
  }
  if (first != last) {
    charge(static_cast<uint64_t>(holes.end() - first));
    holes.erase(first, last);
  }
}

void BorrowChecker::leaving_arm(const Stmt& body, State& branch) {
  const auto outer = branch.held_results();
  for (const auto& st : body.statements) {
    if (!st || !branch.reachable()) {
      continue;
    }
    if (st->kind != Stmt::Return) {
      simple(*st, branch, outer);
      if (borrow_aborted()) {
        return;
      }
      if (st->kind == Stmt::Expression && st->expr &&
          st->expr->kind == Expr::Call && st->expr->terminates) {
        branch.set_reachable(false);
      }
      continue;
    }
    if (st->expr) {
      auto value = expression(*st->expr, branch);
      if (borrow_aborted()) {
        return;
      }
      if (!branch.reachable()) {
        continue;
      }
      check_holes(branch, st->span);
      if (borrow_aborted()) {
        return;
      }
      verify_return(value, st->span);
      if (borrow_aborted()) {
        return;
      }
    }
    // Return transfers only its own value. Earlier arguments of
    // the enclosing expression have no callee on this exit.
    branch.set_held_results(outer);
    check_results(
        branch, st->span,
        st->expr && st->expr->result_constructor && st->expr->text == ".err");
    if (borrow_aborted()) {
      return;
    }
    branch.set_reachable(false);
  }
  branch.set_reachable(false);
}

void BorrowChecker::check_holes(const State& state, Span span) {
  for (const auto& parameter : function.parameters) {
    if (parameter.type.form != Type::MutableReference) {
      continue;
    }
    const auto* local = state.local(parameter.symbol);
    if (!local || local->moved_fields.empty()) {
      continue;
    }
    const auto& hole = local->moved_fields.front();
    std::string message = "field '";
    message += field_name(local->type, hole.path);
    message += "' of '*";
    message += parameter.name;
    message += hole.certain ? "' was" : "' may have been";
    message +=
        " moved out and is not restored before this exit (store it back first)";
    fail_moved("E0206", message, span, hole.span);
    return;
  }
}

bool BorrowChecker::same_place(const Expr& a, const Expr& b) {
  if (a.kind != b.kind) {
    return false;
  }
  switch (a.kind) {
    case Expr::Name:
      return a.symbol >= 0 && a.symbol == b.symbol && a.link_name.Empty() &&
             b.link_name.Empty();
    case Expr::Member:
      return a.field_indices == b.field_indices &&
             same_place(*a.args[0], *b.args[0]);
    case Expr::Dereference:
      return same_place(*a.args[0], *b.args[0]);
    default:
      return false;
  }
}

}  // namespace Agni::borrow_internal
