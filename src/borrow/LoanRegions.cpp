#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <unordered_set>
#include <vector>

#include "borrow/Engine.hpp"
#include "borrow/FlowState.hpp"
#include "borrow/LoanSet.hpp"
#include "borrow/options/BorrowOptions.hpp"
#include "borrow/Places.hpp"
#include "borrow/Tables.hpp"
#include "borrow/Undo.hpp"
#include "borrow/Work.hpp"

namespace Agni::borrow_internal {

BorrowChecker::Live BorrowChecker::active(
    const State& state, int ignore_local,
    std::optional<size_t> held_limit) const {
  Live result;
  auto add = [&](const Reference& reference, bool certain) {
    charge(1);
    result.all.merge(reference.permits);
    if (certain) {
      result.certain.merge(reference.permits);
    }
  };
  charge(1 + state.borrowers().size() + state.deferred().size());
  for (const int id : state.borrowers()) {
    const auto* local = state.local(id);
    if (!local || id == ignore_local || local->status == Local::Moved) {
      continue;
    }
    for (const auto& reference : local->value.references.check()) {
      add(reference, local->status == Local::Ready &&
                         certain_reference(local->value, reference));
    }
  }
  if (close_check()) {
    // Test hook: the holder index must cover every local that holds a
    // reference, but for the sparse engine's stale references (not indexed,
    // outside A; sp6d4 D186).
    state.for_each_local([&](int id, const Local& local) {
      if (!local.value.references.empty() && !state.borrowers().contains(id) &&
          (engine != Agni::Borrow::Engine::Sparse || liveness->addressed(id))) {
        fail_borrow(
            source, "E9000",
            "internal error: a reference holder is missing from the holder "
            "index",
            function.span);
      }
    });
    if (borrow_aborted()) {
      return result;
    }
  }
  for (const auto& action : state.deferred()) {
    for (const auto& value : action.arguments) {
      for (const auto& reference : value.references.check()) {
        add(reference, action.certain && certain_reference(value, reference));
      }
    }
  }
  for (size_t i = 0; i < std::min(state.held().size(),
                                  held_limit.value_or(state.held().size()));
       ++i) {
    const auto& held = state.held()[i];
    if (!held.value) {
      add(held.reference, held.certain);
      continue;
    }
    // D165: certain only for a lone reference (certain_reference checks there
    // is one)
    for (const auto& reference : held.value->references.check()) {
      add(reference, held.certain && certain_reference(*held.value, reference));
    }
  }
  return result;
}

IdSet BorrowChecker::permits_of(const RefSet& refs) {
  if (work_stopped()) {
    return {};
  }
  SiteScope site_scope(Site::region);
  const RefRegions::Handle region = refs.region();
  if (!region) {
    return {};
  }
  IdSet result;
  auto found = permit_memo.find(region);
  if (found != permit_memo.end() &&
      found->second.generation == region->generation) {
    charge(1);
    if (work_stopped()) {
      return {};
    }
    result = found->second.permits;
  } else {
    result = permit_fold(region);
    if (work_stopped()) {
      return {};
    }
    if (policy.m_Fault == Agni::Borrow::Fault::PermitFold) {
      result.insert(INT32_MAX);  // no body reaches that loan id
    }
  }
  // CROSSCHECK (off the meter, like escape_of): hit or fold == the
  // per-reference permit scan of the materialized set (E9000 on a difference).
  if (sparse_crosscheck()) {
    MeterPause pause;
    IdSet scan;
    for (const auto& reference : refs.check()) {
      scan.merge(reference.permits);
    }
    if (scan != result) {
      fail_borrow(
          source, "E9000",
          "internal error: the permit fold differs from the per-reference "
          "scan",
          function.span);
      return {};
    }
  }
  return result;
}

IdSet BorrowChecker::permit_fold(RefRegions::Handle region) {
  charge(1);
  if (work_stopped()) {
    return {};
  }
  return region_table.fold<IdSet>(
      region,
      [this](RefRegions::Handle at) -> const IdSet* {
        const auto memo = permit_memo.find(at);
        return memo != permit_memo.end() &&
                       memo->second.generation == at->generation
                   ? &memo->second.permits
                   : nullptr;
      },
      [this](RefRegions::Handle at, const IdSet& permits) {
        borrow_undo::note_fill(permit_memo, at);
        permit_memo[at] = {at->generation, permits};
      },
      [](const LoanSet& base) {
        IdSet permits;
        for (const auto& reference : base) {
          if (work_stopped()) {
            return permits;
          }
          charge(1);
          if (work_stopped()) {
            return permits;
          }
          permits.merge(reference.permits);
        }
        return permits;
      },
      [](IdSet& into, const IdSet& from) { into.merge(from); }, false,
      work_stopped);
}

EscapeSummary BorrowChecker::escape_explicit(const LoanSet& refs) {
  SiteScope site_scope(Site::region);
  EscapeSummary summary;
  const std::optional<Root> origin =
      function.borrow_source
          ? std::optional<Root>(Root::parameter(
                function.parameters[*function.borrow_source].symbol))
          : std::nullopt;
  for (const auto& reference : refs) {
    if (work_stopped()) {
      return {};
    }
    charge(1);
    if (work_stopped()) {
      return {};
    }
    const auto& root = loans.at(static_cast<size_t>(reference.loan)).path.root;
    summary.foreign =
        summary.foreign || (origin && root != *origin &&
                            !static_text_root(root) && !more_source_root(root));
    summary.temp_resource =
        summary.temp_resource || temporary_resources.contains(root);
    summary.temp_root = summary.temp_root || temporary_roots.contains(root);
    if (auto found = root_scopes.find(root); found != root_scopes.end()) {
      summary.max_scope = std::max(summary.max_scope, found->second);
    }
  }
  return summary;
}

EscapeSummary BorrowChecker::escape_of(const RefSet& refs) {
  SiteScope site_scope(Site::region);
  const RefRegions::Handle region = refs.region();
  if (!region) {
    return {};
  }
  EscapeSummary summary;
  auto found = escape_memo.find(region);
  if (found != escape_memo.end() &&
      found->second.generation == region->generation &&
      found->second.scopes == scope_version) {
    charge(1);
    summary = found->second.summary;
  } else {
    // D432: fold the region DAG; every region visited gets its (generation,
    // scope_version) entry, so the next region built on it misses only its own
    // edges.
    charge(1);
    summary = region_table.fold<EscapeSummary>(
        region,
        [this](RefRegions::Handle at) -> const EscapeSummary* {
          const auto memo = escape_memo.find(at);
          return memo != escape_memo.end() &&
                         memo->second.generation == at->generation &&
                         memo->second.scopes == scope_version
                     ? &memo->second.summary
                     : nullptr;
        },
        [this](RefRegions::Handle at, const EscapeSummary& value) {
          borrow_undo::note_fill(escape_memo, at);
          escape_memo[at] = {at->generation, scope_version, value};
        },
        [this](const LoanSet& base) { return escape_explicit(base); },
        join_escape, false, work_stopped);
  }
  if (work_stopped()) {
    return {};
  }
  if (sparse_crosscheck()) {
    MeterPause pause;
    if (summary != escape_explicit(refs.check())) {
      fail_borrow(
          source, "E9000",
          "internal error: the escape summary differs from the per-reference "
          "scan",
          function.span);
      return {};
    }
  }
  return summary;
}

IdSet BorrowChecker::active_h(const State& state, int ignore_local,
                              std::optional<size_t> held_limit) {
  if (work_stopped()) {
    return {};
  }
  IdSet all;
  charge(1 + state.borrowers().size() + state.deferred().size());
  if (work_stopped()) {
    return {};
  }
  for (const int id : state.borrowers()) {
    if (work_stopped()) {
      return {};
    }
    const auto* local = state.local(id);
    if (!local || id == ignore_local || local->status == Local::Moved) {
      continue;
    }
    all.merge(permits_of(local->value.references));
  }
  if (work_stopped()) {
    return {};
  }
  if (close_check()) {
    state.for_each_local([&](int id, const Local& local) {
      if (!local.value.references.empty() && !state.borrowers().contains(id) &&
          liveness->addressed(id)) {
        fail_borrow(
            source, "E9000",
            "internal error: a reference holder is missing from the holder "
            "index",
            function.span);
      }
    });
    if (borrow_aborted()) {
      return {};
    }
  }
  for (const auto& action : state.deferred()) {
    for (const auto& value : action.arguments) {
      if (work_stopped()) {
        return {};
      }
      all.merge(permits_of(value.references));
    }
  }
  for (size_t i = 0; i < std::min(state.held().size(),
                                  held_limit.value_or(state.held().size()));
       ++i) {
    if (work_stopped()) {
      return {};
    }
    const auto& held = state.held()[i];
    if (!held.value) {
      charge(1);
      if (work_stopped()) {
        return {};
      }
      all.merge(held.reference.permits);
      continue;
    }
    all.merge(permits_of(held.value->references));
  }
  if (work_stopped()) {
    return {};
  }
  if (sparse_crosscheck() && [&] {
        MeterPause pause;
        return all != active(state, ignore_local, held_limit).all;
      }()) {
    if (!borrow_aborted()) {
      fail_borrow(
          source, "E9000",
          "internal error: the H query differs from the explicit live loans",
          function.span);
    }
    return {};
  }
  if (borrow_aborted()) {
    return {};
  }
  return all;
}

bool BorrowChecker::held_now(RefRegions::Handle at, const State& state,
                             const CHolders& holders) {
  SiteScope site_scope(Site::region);
  bool deferred = false, held = false;
  for (const int key : at->holders) {
    charge(1);
    if (key == RefRegions::kDeferred) {
      deferred = true;
    } else if (key == RefRegions::kHeld) {
      held = true;
    } else if (const auto* local = state.local(key);
               local && key != holders.ignore_local &&
               local->status != Local::Moved &&
               local->value.references.region() == at &&
               state.borrowers().contains(key)) {
      return true;
    }
  }
  if (deferred) {
    charge(state.deferred().size());
    for (const auto& action : state.deferred()) {
      for (const auto& value : action.arguments) {
        if (value.references.region() == at) {
          return true;
        }
      }
    }
  }
  if (held) {
    charge(holders.held_count);
    for (size_t i = 0; i < holders.held_count; ++i) {
      const auto& entry = state.held()[i];
      if (entry.value && entry.value->references.region() == at) {
        return true;
      }
    }
  }
  return false;
}

void BorrowChecker::check_holder_index(const State& state,
                                       const CHolders& holders) const {
  const RefRegions* table = ref_regions();
  auto listed = [&](RefRegions::Handle region, int key) {
    if (region && !table->lists_holder(region, key)) {
      fail_borrow(
          source, "E9000",
          "internal error: a live holder is missing from the region holders "
          "index",
          function.span);
    }
  };
  for (const int id : state.borrowers()) {
    const auto* local = state.local(id);
    if (local && id != holders.ignore_local && local->status != Local::Moved) {
      listed(local->value.references.region(), id);
    }
  }
  for (const auto& action : state.deferred()) {
    for (const auto& value : action.arguments) {
      listed(value.references.region(), RefRegions::kDeferred);
    }
  }
  for (size_t i = 0; i < holders.held_count; ++i) {
    const auto& entry = state.held()[i];
    if (entry.value) {
      listed(entry.value->references.region(), RefRegions::kHeld);
    }
  }
}

void BorrowChecker::index_bases(const RefRegions& table) {
  SiteScope site_scope(Site::interval);
  const auto& made = table.made_bases();
  if (bases_indexed < made.size()) {
    borrow_undo::note_value(bases_indexed);
  }
  for (; bases_indexed < made.size(); ++bases_indexed) {
    if (work_stopped()) {
      return;
    }
    charge(1);
    if (work_stopped()) {
      return;
    }
    for (const auto& reference : *made[bases_indexed]->base) {
      borrow_undo::note_append(loan_bases, reference.loan);
      auto& bases = loan_bases[reference.loan];
      if (bases.empty() || bases.back() != made[bases_indexed]) {
        bases.push_back(made[bases_indexed]);
      }
    }
  }
}

IdSet BorrowChecker::live_c(const std::vector<int>& candidates,
                            const State& state, const CHolders& holders,
                            const RefRegions& table) {
  SiteScope site_scope(Site::region);
  IdSet live;
  const std::unordered_set<int> wanted(candidates.begin(), candidates.end());
  charge(1 + candidates.size());
  auto take = [&](const IdSet& permits) {
    if (work_stopped()) {
      return;
    }
    if (permits.size() < wanted.size()) {
      charge(permits.size());
      if (work_stopped()) {
        return;
      }
      for (const int id : permits) {
        if (wanted.contains(id)) {
          live.insert(id);
        }
      }
    } else {
      charge(wanted.size());
      if (work_stopped()) {
        return;
      }
      for (const int id : candidates) {
        if (permits.contains(id)) {
          live.insert(id);
        }
      }
    }
  };
  for (size_t i = 0; i < holders.held_count; ++i) {
    const auto& entry = state.held()[i];
    if (!entry.value) {
      take(entry.reference.permits);
    }
  }
  std::vector<RefRegions::Handle> stack;
  std::unordered_set<int> closure(candidates.begin(), candidates.end());
  std::vector<int> loans_to_visit(candidates.begin(), candidates.end());
  while (!loans_to_visit.empty()) {
    if (work_stopped()) {
      return {};
    }
    const int loan = loans_to_visit.back();
    loans_to_visit.pop_back();
    charge(1);
    if (auto found = loan_bases.find(loan); found != loan_bases.end()) {
      stack.insert(stack.end(), found->second.begin(), found->second.end());
    }
    if (auto children = loan_children.find(loan);
        children != loan_children.end()) {
      for (const int child : children->second) {
        if (closure.insert(child).second) {
          loans_to_visit.push_back(child);
        }
      }
    }
  }
  std::unordered_set<RefRegions::Handle> seen;
  while (!stack.empty() && live.size() < wanted.size()) {
    if (work_stopped()) {
      return {};
    }
    const RefRegions::Handle at = stack.back();
    stack.pop_back();
    if (!seen.insert(at).second) {
      continue;
    }
    charge(1);
    if (work_stopped()) {
      return {};
    }
    if (!at->holders.empty() && held_now(at, state, holders)) {
      for (const auto& reference : table.materialize(at, work_stopped)) {
        if (work_stopped()) {
          return {};
        }
        take(reference.permits);
      }
    }
    if (work_stopped()) {
      return {};
    }
    stack.insert(stack.end(), at->ups.begin(), at->ups.end());
  }
  return live;
}

IdSet BorrowChecker::active_c(const Access& place, bool write,
                              const State& state) {
  SiteScope site_scope(Site::interval);
  const RefRegions* table = ref_regions();
  const auto root = loans_by_root.find(place.path.root);
  if (!table || root == loans_by_root.end()) {
    return {};
  }
  std::vector<int> candidates;
  for (const int id : root->second) {
    if (work_stopped()) {
      return {};
    }
    charge(1);
    if (work_stopped()) {
      return {};
    }
    if (!place.permits.contains(id) && conflicting(place, write, id)) {
      candidates.push_back(id);
    }
  }
  if (candidates.empty()) {
    return {};
  }
  index_bases(*table);
  const CHolders holders =
      c_holders(state, place.ignore_local, place.held_limit);
  return live_c(candidates, state, holders, *table);
}

const Loan* BorrowChecker::outliving_c(const State& state, int level,
                                       const std::vector<Root>& roots) {
  SiteScope site_scope(Site::interval);
  const RefRegions* table = ref_regions();
  if (!table) {
    return nullptr;
  }
  std::vector<int> candidates;
  for (const Root& closing : roots) {
    if (work_stopped()) {
      return nullptr;
    }
    const auto root = loans_by_root.find(closing);
    const auto declared = root_scopes.find(closing);
    if (root == loans_by_root.end() || declared == root_scopes.end() ||
        declared->second < level) {
      continue;
    }
    charge(root->second.size());
    candidates.insert(candidates.end(), root->second.begin(),
                      root->second.end());
  }
  if (candidates.empty()) {
    return nullptr;
  }
  index_bases(*table);
  const CHolders holders = c_holders(state, -1, std::nullopt);
  const IdSet live = live_c(candidates, state, holders, *table);
  return live.empty() ? nullptr : &loans.at(static_cast<size_t>(*live.begin()));
}

}  // namespace Agni::borrow_internal
