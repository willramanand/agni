#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "borrow/Engine.hpp"
#include "borrow/Facts.hpp"
#include "borrow/FlowState.hpp"
#include "borrow/LoanSet.hpp"
#include "borrow/options/BorrowOptions.hpp"
#include "borrow/PlaceIndex.hpp"
#include "borrow/Places.hpp"
#include "borrow/ReceiverViews.hpp"
#include "borrow/Work.hpp"
#include "diagnostic_rules.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/receiver_view.h"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "syntax/Identifier.hpp"

namespace Agni::borrow_internal {

void BorrowChecker::add_loan(Loan loan, bool signature) {
  // D188 A guard: the sparse engine's stale-reference mask (D186) is sound only
  // while every loan root is in A, so a root outside it reruns the body dense
  // (check_body); CLOSE_CHECK turns it into E9000. Globals carry no local
  // state; signature loans are not `&` sites.
  const Root root = loan.path.root;
  if (body_engine == Agni::Borrow::Engine::Sparse && !signature &&
      (root.is_local() || root.is_parameter()) && liveness &&
      !liveness->addressed(root.symbol())) {
    if (close_check()) {
      fail_borrow(
          source, "E9000",
          "internal error: loan root outside the addressed set (A) in '" +
              function.name + "'",
          loan.span);
      return;
    }
    borrow_abort() = BorrowAbort::addressed_miss;
    return;
  }
  place_index.add_loan(loan.path.root, loan.path.fields, loan.mut);
  if (body_engine ==
      Agni::Borrow::Engine::Sparse) {  // the C side's index: the dense oracle pays nothing
    loans_by_root[loan.path.root].push_back(static_cast<int>(loans.size()));
  }
  record_loan(source, loan.span, loan.mut);  // R3d.5 facts hook (D260)
  loans.push_back(std::move(loan));
}

bool BorrowChecker::conflicting(const Access& place, bool write, int id) const {
  SiteScope site_scope(Site::interval);
  const auto& loan = loans.at(static_cast<size_t>(id));
  if (!overlaps(place.path, loan.path) || (!write && !loan.mut)) {
    return false;
  }
  if (loan.handle_read && place.path.fields.size() > loan.path.fields.size() &&
      place.path.fields[loan.path.fields.size()] == owner_deref) {
    return false;
  }
  if (place.handle_read && loan.path.fields.size() > place.path.fields.size() &&
      std::equal(place.path.fields.begin(), place.path.fields.end(),
                 loan.path.fields.begin()) &&
      loan.path.fields[place.path.fields.size()] == owner_deref) {
    return false;
  }
  return true;
}

void BorrowChecker::access(const Access& place, bool write, const State& state,
                           Span span, const Expr* site,
                           const Expr* destination) {
  if (borrow_aborted() || !state.reachable() || !region_checks) {
    return;
  }
  if (place_index.overlapping(place.path.root, place.path.fields, !write) ==
      0) {
    return;
  }
  if (h_side()) {
    // H finds whether any live loan conflicts; a hit replays the step's query
    // with the explicit sets on the same state, which raises the exact dense
    // diagnostic (lowest loan id, certain / may wording, E0902). A replay that
    // raises nothing = E9000.
    auto h_query = [&] {
      for (const int id : active_h(state, place.ignore_local, place.held_limit)
                              .minus(place.permits)) {
        if (work_stopped()) {
          return false;
        }
        charge(1);
        if (work_stopped()) {
          return false;
        }
        if (conflicting(place, write, id)) {
          return true;
        }
      }
      return false;
    };
    // sp6g3b: H and C dovetailed, the first done decides.
    const bool hit = dovetail(
        h_query, [&] { return !active_c(place, write, state).empty(); });
    if (borrow_aborted()) {
      return;
    }
    if (sparse_crosscheck()) {
      MeterPause pause;
      const IdSet c_side = active_c(place, write, state);
      if (h_query() != hit) {
        fail_borrow(
            source, "E9000",
            "internal error: the dovetail answer differs from the H query "
            "(access)",
            span);
        return;
      }
      IdSet expected;
      for (const int id : active(state, place.ignore_local, place.held_limit)
                              .all.minus(place.permits)) {
        if (conflicting(place, write, id)) {
          expected.insert(id);
        }
      }
      if (borrow_aborted()) {
        return;
      }
      if (c_side != expected || c_side.empty() == hit) {
        fail_borrow(
            source, "E9000",
            "internal error: the C query differs from the explicit conflicting "
            "loans",
            span);
        return;
      }
    }
    if (!hit) {
      return;
    }
    access_explicit(place, write, state, span, site, destination);
    if (borrow_aborted()) {
      return;
    }
    fail_borrow(
        source, "E9000",
        "internal error: the replay of an access conflict raised nothing",
        span);
    return;
  }
  access_explicit(place, write, state, span, site, destination);
}

void BorrowChecker::drop_carried(const LoanSet& carried, const State& state,
                                 std::optional<Span> span) {
  if (carried.empty()) {
    return;
  }
  struct Note {
    bool& on;
    ~Note() { on = false; }
  } note{drop_use_note = true};
  const Span at =
      span ? *span
           : loans.at(static_cast<size_t>((*carried.begin()).loan)).span;
  carried_access(carried, true, state, at);
}

std::string BorrowChecker::diagnostic_place(const Expr* named,
                                            Span span) const {
  if (named && named->kind == Expr::Borrow && !named->args.empty()) {
    named = named->args.front().get();
  }
  if (named && named->kind == Expr::Name && ValidIdentifier(named->text)) {
    return named->text;
  }
  if (span.m_Start < span.m_End && span.m_End <= source.m_Text.size()) {
    const auto text =
        std::string_view(source.m_Text).substr(span.m_Start, span.m_End - span.m_Start);
    if (ValidIdentifier(text)) {
      return std::string(text);
    }
  }
  return {};
}

void BorrowChecker::lost_loop_origin(Span span, Span loan, bool returned,
                                     const Expr* site) const {
  auto diagnostic = diagnostic_rules::error(
      source,
      returned ? diagnostic_rules::returned_origin
               : diagnostic_rules::reborrow_identity,
      span,
      returned
          ? "loop-carried returned-borrow origin requires a more precise "
            "analysis"
          : "loop-carried reborrow identity requires a more precise analysis",
      returned ? "borrow-result" : "reborrow",
      "End the borrow in each iteration and borrow from the owner again in the "
      "next one.");
  diagnostic.m_Facts->m_Place = diagnostic_place(site, span);
  diagnostic.m_Facts->m_Origin.push_back(
      {"loan", source.Locate(loan),
       "this borrow site can run in more than one iteration"});
  fail_borrow(source, std::move(diagnostic));
}

void BorrowChecker::access_explicit(const Access& place, bool write,
                                    const State& state, Span span,
                                    const Expr* site, const Expr* destination) {
  // Ascending loan ids, as the ordered map this replaced: the first conflict
  // reported is the same loan.
  const auto live = active(state, place.ignore_local, place.held_limit);
  if (borrow_aborted()) {
    return;
  }
  for (const int id : live.all.minus(place.permits)) {
    if (borrow_aborted()) {
      return;
    }
    charge(1);
    if (borrow_aborted()) {
      return;
    }
    const bool certain = live.certain.contains(id);
    if (!conflicting(place, write, id)) {
      continue;
    }
    const auto own = site ? identities.find(site) : identities.end();
    if (own != identities.end() &&
        std::any_of(own->second.begin(), own->second.end(),
                    [&](const auto& entry) { return entry.second == id; })) {
      lost_loop_origin(span, loans.at(static_cast<size_t>(id)).span, false,
                       site);
      return;
    }
    conflict(state, id, certain && place.certain, write, span, site,
             destination);
    return;
  }
}

const Expr* BorrowChecker::deferred_receiver(const State& state, int id,
                                             const Loan& loan) const {
  if (!receiver_views || loan.anchor || loan.handle_read) {
    return nullptr;
  }
  for (const auto& action : state.deferred()) {
    if (!action.site || action.site->kind != Stmt::Defer ||
        !action.site->expr) {
      continue;
    }
    const auto& call = *action.site->expr;
    if (call.kind != Expr::Call || call.dyn_slot != -1 || call.args.empty()) {
      continue;
    }
    const auto* receiver = call.args[0].get();
    const auto by_site = identities.find(receiver);
    if (by_site == identities.end()) {
      continue;
    }
    const auto found = by_site->second.find({loan.path, loan.mut});
    if (found != by_site->second.end() && found->second == id) {
      const auto* method = receiver_views->callee(call).second;
      if (method && method->receiver) {
        return receiver;
      }
    }
  }
  return nullptr;
}

void BorrowChecker::receiver_contract(Diagnostic& diagnostic,
                                      DiagnosticFacts& facts,
                                      const Expr* site) const {
  if (!site || !current_call || !receiver_views ||
      current_call->dyn_slot != -1 || current_call->args.empty() ||
      !current_call->args.front()) {
    return;
  }
  const Expr* front = current_call->args.front().get();
  if (site != front &&
      (front->args.empty() || site != front->args.front().get())) {
    return;
  }
  const auto rv = resolve_call_receiver_view(program, receiver_views,
                                             current_unit, *current_call);
  const Function* method = rv.callee;
  const size_t unit = rv.callee_unit;
  if (!method || !method->receiver || rv.same_package ||
      unit >= program.units.size() || method->parameters.empty() ||
      method->exported_receiver_view.active ||
      !method->parameters.front().type.reference()) {
    return;
  }
  const auto* declaration = program.units[unit]->source;
  const auto span = method->parameters.front().span;
  const bool is_mut =
      method->parameters.front().type.form == Type::MutableReference;
  const bool has_decl_loc = declaration && span.m_Start < span.m_End &&
                            span.m_End <= declaration->m_Text.size();
  if (has_decl_loc) {
    const std::string contract_msg =
        is_mut ? "this method requires exclusive access to the whole receiver"
               : "this method borrows the whole receiver";
    facts.m_Origin.push_back(
        {"contract", declaration->Locate(span), contract_msg});
    diagnostic.m_Related.emplace_back(declaration->Locate(span), contract_msg);
  }
  if (method->inferred_receiver_view.active &&
      !method->inferred_receiver_view.entries.empty()) {
    const std::string suggested =
        format_receiver_view(program, *method, method->inferred_receiver_view);
    if (!suggested.empty()) {
      std::string fixit = "receiver view inference is package-scoped; write `" +
                          suggested + "` on `self` of `" + method->name +
                          "` to export its field-scoped borrow across packages";
      facts.m_Notes.push_back(fixit);
      diagnostic.m_Related.emplace_back(
          has_decl_loc ? declaration->Locate(span) : source.Locate(site->span),
          std::move(fixit));
    }
  }
}

void BorrowChecker::conflict(const State& state, int id, bool certain,
                             bool write, Span span, const Expr* site,
                             const Expr* destination) {
  const auto& loan = loans.at(static_cast<size_t>(id));
  const auto [line, column] = source.Position(loan.span.m_Start);
  const std::string kind = loan.mut ? "exclusive" : "shared";
  const std::string at = std::to_string(line) + ":" + std::to_string(column);
  const auto rule = !certain   ? diagnostic_rules::possible_conflict
                    : loan.mut ? diagnostic_rules::live_exclusive
                               : diagnostic_rules::live_shared;
  auto diagnostic = diagnostic_rules::error(
      source, rule, span,
      certain ? "access conflicts with " + kind + " loan at " + at
              : "access may conflict: " + kind +
                    " loan live on a path through " + at,
      write ? "exclusive-access" : "shared-access",
      certain ? "Finish using the borrowed value before this access."
              : "End the loan on every incoming path or keep the access in a "
                "separate branch.");
  auto& facts = *diagnostic.m_Facts;
  const auto related = [&](const char* role, Span at_span,
                           std::string message) {
    diagnostic.m_Related.emplace_back(source.Locate(at_span), std::move(message));
    const auto& [location, text] = diagnostic.m_Related.back();
    facts.m_Origin.push_back({role, location, text});
  };
  // A destination supplies display information only. Passing it as the borrow
  // site would also change the loop-carried alias test.
  facts.m_Place = diagnostic_place(destination ? destination : site, span);
  std::string loan_note = kind + " loan taken here";
  if (const auto* receiver = deferred_receiver(state, id, loan)) {
    if (!loan.mut && receiver->type.form == Type::MutableReference) {
      loan_note =
          "defer captures an `&mut` receiver here. The method only reads this "
          "field, so its shared loan lasts until the block exits";
    } else {
      loan_note =
          "defer holds this " + kind + " receiver loan until the block exits";
    }
  }
  related("loan", loan.span, std::move(loan_note));
  receiver_contract(diagnostic, facts, site);
  if (drop_use_note) {
    related("drop", span,
            "the value holding this loan runs a destructor where its scope "
            "ends or it is "
            "overwritten, which may "
            "use the loan; end the other borrow first, or move the value out "
            "before");
  }
  for (const auto& head : for_heads) {
    if (loan.span.m_Start >= head.m_Start && loan.span.m_Start < head.m_End) {
      // L1 slice 2: name the live borrow the loop holds and the way out.
      related(
          "loop", head,
          "the `for` loop borrows this until the loop ends; change the "
          "sequence "
          "after the loop, or loop over indices (`for (i in 0..xs.len())`)");
      break;
    }
  }
  if (auto note = iterator_note(loan.span)) {
    related("iterator", loan.span, std::move(*note));
  }
  const DefaultUnionOrigin* union_info = nullptr;
  bool non_union_holder = false;
  const auto inspect_holder = [&](const Reference& ref) {
    if (!ref.permits.contains(id)) {
      return;
    }
    if (const auto union_it = default_union_loans.find(ref.loan);
        union_it != default_union_loans.end()) {
      if (!union_info) {
        union_info = &union_it->second;
      }
    } else {
      non_union_holder = true;
    }
  };
  for (const int holder_id : state.borrowers()) {
    const auto* local = state.local(holder_id);
    if (!local || local->status == Local::Moved) {
      continue;
    }
    for (const auto& ref : local->value.references.check()) {
      inspect_holder(ref);
    }
  }
  for (const auto& action : state.deferred()) {
    for (const auto& value : action.arguments) {
      for (const auto& ref : value.references.check()) {
        inspect_holder(ref);
      }
    }
  }
  for (const auto& held : state.held()) {
    if (!held.value) {
      inspect_holder(held.reference);
      continue;
    }
    for (const auto& ref : held.value->references.check()) {
      inspect_holder(ref);
    }
  }
  if (union_info && !non_union_holder &&
      union_info->borrowed_params.size() >= 2) {
    const auto& info = *union_info;
    std::string all_inputs;
    std::string narrow_targets;
    for (size_t i = 0; i < info.borrowed_params.size(); ++i) {
      if (i > 0) {
        all_inputs += i + 1 == info.borrowed_params.size() ? " and " : ", ";
      }
      all_inputs += "'" + info.borrowed_params[i] + "'";
      if (!info.conflicting_param.empty() &&
          info.borrowed_params[i] != info.conflicting_param) {
        if (!narrow_targets.empty()) {
          narrow_targets += ", ";
        }
        narrow_targets += info.borrowed_params[i];
      }
    }
    std::string note = "result may borrow " + all_inputs +
                       " (default: every borrowed input); ";
    if (!narrow_targets.empty()) {
      note += "write `from " + narrow_targets + "` on `" + info.callee_name +
              "` to narrow";
    } else {
      note += "write a `from` clause on `" + info.callee_name + "` to narrow";
    }
    facts.m_Notes.push_back(std::move(note));
    if (info.callee_unit < program.units.size() &&
        program.units[info.callee_unit]->source) {
      const auto* callee_src = program.units[info.callee_unit]->source;
      if (info.callee_span.m_Start < info.callee_span.m_End &&
          info.callee_span.m_End <= callee_src->m_Text.size()) {
        facts.m_Origin.push_back(
            {"contract", callee_src->Locate(info.callee_span),
             "this function defaults to borrowing every borrowed input"});
      }
    }
  }
  fail_borrow(source, std::move(diagnostic));
}

[[nodiscard]] std::optional<std::string> BorrowChecker::iterator_note(
    Span span) const {
  const std::string_view text = source.m_Text;
  if (span.m_End > text.size() || span.m_Start >= span.m_End) {
    return std::nullopt;
  }
  const std::string_view loaned =
      text.substr(span.m_Start, span.m_End - span.m_Start);
  const std::string_view after = text.substr(span.m_End);
  std::string_view receiver;
  std::string_view method;
  for (const std::string_view m : {"iter_mut", "iter"}) {
    const std::string call = '.' + std::string(m) + "()";
    if (after.starts_with(call.substr(0, call.size() - 1))) {
      receiver = loaned;
      method = m;
      break;
    }
    if (loaned.ends_with(call)) {
      receiver = loaned.substr(0, loaned.size() - call.size());
      method = m;
      break;
    }
  }
  if (method.empty() || receiver.empty() ||
      receiver.find_first_of("\n;{}") != std::string_view::npos) {
    return std::nullopt;
  }
  std::string note = "the iterator from `";
  note += receiver;
  note += '.';
  note += method;
  note += "()` borrows `";
  note += receiver;
  note += "` until its last use; finish iterating before changing `";
  note += receiver;
  note +=
      "`, or collect the changes first and apply them after (`retain` / "
      "indices)";
  return note;
}

Reference BorrowChecker::borrow(const Expr& point, const Access& place,
                                bool mut, State& state, bool check) {
  if (borrow_aborted()) {
    return {0, {}};
  }
  if (mut && !place.mut) {
    fail_borrow_rule(
        source, diagnostic_rules::shared_source, point.span,
        "exclusive access cannot be obtained from a shared loan",
        "exclusive-access", "Take a shared reference for a read-only access.",
        diagnostic_place(&point, point.span),
        {{"expression", point.span, "this access needs an exclusive loan"}});
    return {0, {}};
  }
  auto& by_path = identities[&point];
  auto key = std::pair{place.path, mut};
  auto found = by_path.find(key);
  int id = found == by_path.end() ? next_loan(point.span) : found->second;
  if (borrow_aborted()) {
    return {0, {}};
  }
  if (place.permits.contains(id)) {
    // A plain shared &*r at this same site and path only reads. Reusing its
    // shared id adds no permission (it is already in r's permits). Keep the
    // normal access check, ancestor permits and liveness below. Exclusive
    // loans and referents carrying other borrows still need distinct origins.
    const bool shared_reborrow =
        !mut && point.kind == Expr::Borrow &&
        point.args[0]->kind == Expr::Dereference &&
        point.args[0]->args[0]->type.form == Type::SharedReference &&
        !point.args[0]->type.contains_borrow();
    if (!shared_reborrow) {
      lost_loop_origin(point.span, point.span, false, &point);
      return {0, {}};
    }
  }
  if (check) {
    access(place, mut, state, point.span, &point);
    if (borrow_aborted()) {
      return {0, {}};
    }
  }
  if (found == by_path.end()) {
    // The sparse addressed check can stop the oracle pass. Publish an id only
    // after its loan exists, since the checking pass reuses this table.
    add_loan({place.path, mut, point.span, place.handle_read});
    if (borrow_aborted()) {
      return {0, {}};
    }
    by_path[std::move(key)] = id;
    if (oracle_loans != SIZE_MAX) {
      oracle_indexed.resize(loans.size() - oracle_loans, true);
    }
  } else if (const auto at = static_cast<size_t>(id) - oracle_loans;
             static_cast<size_t>(id) >= oracle_loans && !oracle_indexed[at]) {
    // D410: an oracle-pass loan enters the place index when the sparse pass
    // first takes it, as without the oracle (the index is an access() skip
    // filter: units).
    oracle_indexed[at] = true;
    place_index.add_loan(place.path.root, place.path.fields, mut);
  }
  // sp6g2 child-loan edges (C side): direct parents only (the loans of the
  // references dereferenced), so a chain's edges are n; the query closes them
  // by BFS. Recorded in every sparse-body pass (the oracle-first dense pass
  // too: extra edges only widen C's candidates, which the exact permits check
  // filters), one unit per parent.
  for (const int parent :
       body_engine == Agni::Borrow::Engine::Sparse ? place.parents : IdSet()) {
    if (borrow_aborted()) {
      return {0, {}};
    }
    charge(1);
    if (borrow_aborted()) {
      return {0, {}};
    }
    if (parent != id && policy.m_Fault != Agni::Borrow::Fault::Edges &&
        child_edges
            .insert(
                (static_cast<uint64_t>(static_cast<uint32_t>(parent)) << 32) |
                static_cast<uint32_t>(id))
            .second) {
      loan_children[parent].push_back(id);
    }
  }
  Reference result{id, place.permits};
  result.permits.insert(id);
  if (body_engine == Agni::Borrow::Engine::Sparse && sparse_crosscheck()) {
    check_permits_closure(result);
  }
  return result;
}

void BorrowChecker::check_permits_closure(const Reference& reference) {
  MeterPause pause;
  for (const int permit : reference.permits) {
    if (permit == reference.loan) {
      continue;
    }
    std::vector<int> stack{permit};
    std::unordered_set<int> seen{permit};
    bool found = false;
    while (!stack.empty() && !found) {
      const int loan = stack.back();
      stack.pop_back();
      auto children = loan_children.find(loan);
      if (children == loan_children.end()) {
        continue;
      }
      for (const int child : children->second) {
        found = found || child == reference.loan;
        if (seen.insert(child).second) {
          stack.push_back(child);
        }
      }
    }
    if (!found) {
      fail_borrow(
          source, "E9000",
          "internal error: a reference permits a loan that is not "
          "its own or an ancestor of it (I7 permits)",
          function.span);
      return;
    }
  }
}

}  // namespace Agni::borrow_internal
