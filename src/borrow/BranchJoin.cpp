#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iostream>
#include <optional>
#include <queue>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "borrow/Cfg.hpp"
#include "borrow/Engine.hpp"
#include "borrow/Facts.hpp"
#include "borrow/FlowState.hpp"
#include "borrow/LoanSet.hpp"
#include "borrow/options/BorrowOptions.hpp"
#include "borrow/PlaceIndex.hpp"
#include "borrow/Places.hpp"
#include "borrow/Ssa.hpp"
#include "borrow/StaticDefs.hpp"
#include "borrow/Tables.hpp"
#include "borrow/Undo.hpp"
#include "borrow/Work.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Type.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni::borrow_internal {

void BorrowChecker::branch_if(const Stmt& st, State state,
                              std::vector<std::optional<State>>& outs) {
  // Spec l.263: `if let v = &opt` / `&mut opt` binds `&T` / `&mut T` to the
  // payload.
  const bool borrowed =
      st.kind == Stmt::IfLet && st.condition->type.reference();
  Value value;
  {
    FullExprScope full_expr(*this);
    value = borrowed ? scrutinee_value(*st.condition, state)
                     : expression(*st.condition, state);
  }
  if (borrow_aborted() || !state.reachable()) {
    return;
  }
  state.clear_held();
  state.set_held_results({});
  if (borrowed) {
    // The referent's presence is not tracked: both edges stay possible.
    auto branch = state;
    auto payload = borrowed_payload(*st.condition, value, {optional_payload},
                                    st.type, branch);
    if (borrow_aborted()) {
      return;
    }
    store(branch, st.symbol, st.type, std::move(payload), scope + 1, st.span);
    if (borrow_aborted()) {
      return;
    }
    prune_body(branch, st);
    if (borrow_aborted()) {
      return;
    }
    outs[0] = std::move(branch);
    outs[1] = std::move(state);
    return;
  }
  if (st.kind == Stmt::IfLet) {
    if (value.present()) {
      auto present = projection(value, {optional_payload}, st.type);
      auto branch = state;
      store(branch, st.symbol, st.type, std::move(present), scope + 1, st.span);
      if (borrow_aborted()) {
        return;
      }
      prune_body(branch, st);
      if (borrow_aborted()) {
        return;
      }
      outs[0] = std::move(branch);
    }
    if (value.absences.contains(0)) {
      outs[1] = std::move(state);
    }
    return;
  }
  outs[0] = state;
  outs[1] = std::move(state);
}

void BorrowChecker::branch_match(const Stmt& st, State state,
                                 std::vector<std::optional<State>>& outs) {
  const auto& e = *st.expr;
  const auto outer = state.held_results();
  Value scrutinee;
  {
    FullExprScope full_expr(*this);
    scrutinee = match_scrutinee(e, state);
  }
  if (borrow_aborted() || !state.reachable()) {
    return;
  }
  state.set_held_results(outer);
  state.clear_held();
  freeze_guards(e, scrutinee);
  const bool has_struct_pattern =
      std::any_of(e.arms.begin(), e.arms.end(),
                  [](const auto& a) { return a->is_struct_pattern; });
  for (size_t index = 0; index < e.arms.size(); ++index) {
    if (borrow_aborted()) {
      return;
    }
    const auto& arm = e.arms[index];
    if (!match_arm_possible(e, *arm, scrutinee, has_struct_pattern)) {
      continue;
    }
    auto branch = state;
    ++scope;
    for (size_t i = 0; i < arm->symbols.size(); ++i) {
      if (arm->symbols[i] >= 0) {
        auto payload = match_payload(e, *arm, i, scrutinee, branch);
        if (borrow_aborted()) {
          --scope;
          return;
        }
        store(branch, arm->symbols[i], arm->types[i], std::move(payload), scope,
              arm->span);
        if (borrow_aborted()) {
          --scope;
          return;
        }
      }
    }
    --scope;
    prune(branch, liveness->arm(arm.get()));
    if (borrow_aborted()) {
      return;
    }
    outs[index] = std::move(branch);
  }
}

void BorrowChecker::forward(State start) {
  struct ForwardCfgScope {
    BorrowTables& t;
    borrow_cfg::Forward owned;
    bool pooled = false;
    ForwardCfgScope(BorrowTables& tables, const Stmt& body) : t(tables) {
      if (!tables.forward_cfg_in_use) {
        borrow_cfg::build_forward_into(body, t.forward_cfg);
        t.forward_cfg_in_use = true;
        pooled = true;
      } else {
        borrow_cfg::build_forward_into(body, owned);
      }
    }
    ForwardCfgScope(const ForwardCfgScope&) = delete;
    ForwardCfgScope& operator=(const ForwardCfgScope&) = delete;
    ~ForwardCfgScope() {
      if (pooled) {
        t.forward_cfg_in_use = false;
      }
    }
    const borrow_cfg::Forward& get() const noexcept {
      return pooled ? t.forward_cfg : owned;
    }
  } const forward_scope(tables, *function.body);
  const auto& graph = forward_scope.get();
  const auto rank = borrow_cfg::forward_rank(graph);
  // sp6h: this pass's static-defs rows (CROSSCHECK; the oracle pass nests its
  // own).
  std::optional<MayDefs> def_classes;
  std::optional<StaticDefs> defs;
  if (sparse_crosscheck()) {
    MeterPause pause;
    def_classes.emplace(function, program);
    defs.emplace(*def_classes, graph,
                 policy.m_Fault == Agni::Borrow::Fault::StaticM);
    static_def_count = defs->size();
  }
  struct DefsScope {
    const StaticDefs*& slot;
    const StaticDefs* outer;
    DefsScope(const StaticDefs*& slot, const StaticDefs* mine)
        : slot(slot), outer(std::exchange(slot, mine)) {}
    DefsScope(const DefsScope&) = delete;
    DefsScope& operator=(const DefsScope&) = delete;
    ~DefsScope() { slot = outer; }
  } defs_scope(step_defs, defs ? &*defs : nullptr);
  const size_t count = graph.blocks.size();
  std::vector<std::optional<State>> entry(count);
  std::vector<std::vector<std::optional<State>>> outs(count);
  std::vector<bool> queued(count, false);
  std::priority_queue<std::pair<uint32_t, uint32_t>,
                      std::vector<std::pair<uint32_t, uint32_t>>,
                      std::greater<>>
      work;
  auto enqueue = [&](uint32_t block) {
    if (!queued[block] && rank[block] != UINT32_MAX) {
      queued[block] = true;
      work.emplace(rank[block], block);
    }
  };
  // sp6i slice 2 (D422): shared loop-head phis under the sparse engine. Guard:
  // the head's entry edge brings the owner's phi (or the owner's entry handle,
  // before its phi is made), else the head keeps its own phi (exact either way;
  // sharing saves the per-(head, symbol) versions that made nloops3 quadratic).
  // Declared before join_keys, which points at it, so it outlives the key.
  std::optional<ShareForest> share;
  const auto heads =
      std::count_if(graph.blocks.begin(), graph.blocks.end(),
                    [](const auto& block) { return block.loop_head; });
  auto shared_owner = [&](const JoinKey& key, int slot) -> uint32_t {
    const uint32_t h = key.block;
    const uint32_t o = share->owner(h, slot);
    if (o == h) {
      return h;
    }
    const auto h_preds = graph.block_predecessors(h);
    const auto& edge = h_preds[0];
    if (edge.index >= outs[edge.from].size() || !outs[edge.from][edge.index]) {
      return h;
    }
    const Local* in = outs[edge.from][edge.index]->local(slot);
    const RefRegions::Handle x = in ? in->value.references.region() : nullptr;
    if (!x) {
      return h;
    }
    if (x == ref_regions()->find_phi({o, slot})) {
      ++shared_joins;
      return o;
    }
    const Local* at = entry[o] ? entry[o]->local(slot) : nullptr;
    if (at && at->value.references.region() == x) {
      ++shared_joins;
      return o;
    }
    return h;
  };
  JoinKey join_keys;  // sp6e3: keyed join context (defer-argument slots
                      // numbered per body)
  if (ref_regions() && !share_disabled() &&
      heads >= 2) {  // sharing needs a nest
    {
      MeterPause pause;
      MayDefs classes(function, program);
      const StaticDefs rows(classes, graph, false);
      share.emplace(graph, rows);
    }
    {
      SiteScope site_scope(Site::region);
      charge(share->units);
    }
    join_keys.owner_context = &shared_owner;
    join_keys.owner = [](const void* context, const JoinKey& key, int slot) {
      return (*static_cast<const decltype(shared_owner)*>(context))(key, slot);
    };
  }
  // D410 (sp6e5 pulled into sp6e3): under the sparse engine the crosscheck is
  // oracle-first (the dense pass runs first, its fixpoint entries are compared
  // at this one's fixpoint).
  std::vector<std::optional<State>> oracle;
  const bool oracle_first =
      engine == Agni::Borrow::Engine::Sparse && sparse_crosscheck();
  if (oracle_first) {
    ++oracle_runs;
    oracle = oracle_pass(start);
    if (borrow_aborted()) {
      return;
    }
  }
  std::optional<State> initial = std::move(start);
  // Sparse engine (sp6 §4): the worklist below is phase 1, checks off; once it
  // drains, phase 2 re-runs every reached block once in RPO on its fixpoint
  // entry with the checks on. Outs equal to phase 1's -> done (accept needs a
  // clean pass). Different (a stale region snapshot; never with eager sets) ->
  // keep the new outs, enqueue the successors and resume phase 1, then validate
  // again.
  const bool phased = engine == Agni::Borrow::Engine::Sparse;
  std::vector<uint32_t> order;
  if (phased) {
    region_checks = false;
    for (uint32_t block = 0; block < count; ++block) {
      if (rank[block] != UINT32_MAX) {
        order.push_back(block);
      }
    }
    std::sort(order.begin(), order.end(),
              [&](uint32_t a, uint32_t b) { return rank[a] < rank[b]; });
  }
  auto validate = [&] {
    if (!phased) {
      return false;
    }
    region_checks = true;
    bool stale = false;
    std::vector<std::optional<State>> again;
    for (const uint32_t at : order) {
      if (borrow_aborted()) {
        return false;
      }
      if (!entry[at]) {
        continue;
      }
      ++phase2_runs;
      transfer(graph, graph.blocks[at], *entry[at], again);
      if (borrow_aborted()) {
        return false;
      }
      if (again != outs[at]) {
        stale = true;
        outs[at] = std::move(again);
        const auto succs = graph.block_successors(at);
        for (size_t i = 0; i < succs.size(); ++i) {
          if (outs[at][i]) {
            enqueue(succs[i]);
          }
        }
      }
    }
    if (!stale) {
      return false;
    }
    ++validations;
    region_checks = false;
    return true;
  };
  enqueue(0);
  while (!work.empty() || validate()) {
    if (borrow_aborted()) {
      return;
    }
    if (work.empty()) {
      continue;  // stale outs that fed no successor: the next pass is clean
    }
    const uint32_t at = work.top().second;
    work.pop();
    queued[at] = false;
    const auto& block = graph.blocks[at];
    struct Keyed {  // sp6e3: this block's entry joins are keyed phis (sparse
                    // only)
      explicit Keyed(JoinKey* key, uint32_t at, bool head) {
        if (key) {
          key->block = at;
          key->head = head;
          join_key() = key;
          ref_regions()->begin_join();  // D411: n-ary non-head phis
        }
      }
      Keyed(const Keyed&) = delete;
      Keyed& operator=(const Keyed&) = delete;
      ~Keyed() {
        if (join_key()) {  // a throw mid-join: drop what it gathered (end_join
                           // charges)
          ref_regions()->abandon_join();
        }
        join_key() = nullptr;
      }
    };
    std::optional<Keyed> keyed;
    keyed.emplace(ref_regions() ? &join_keys : nullptr, at, block.loop_head);
    std::optional<State> joined;
    if (at == 0) {
      joined = std::move(initial);
      initial.reset();
    }
    for (const auto& edge : graph.block_predecessors(at)) {
      if (borrow_aborted()) {
        break;
      }
      ++forward_scans;
      if (edge.index >= outs[edge.from].size() ||
          !outs[edge.from][edge.index]) {
        continue;
      }
      const auto& out = *outs[edge.from][edge.index];
      joined = joined ? unite(std::move(*joined), out) : out;
    }
    if (!borrow_aborted() && block.loop_head && entry[at] && joined) {
      joined = unite(*entry[at], *joined);
    }
    if (join_key()) {
      if (borrow_aborted()) {
        ref_regions()->abandon_join();
      } else {
        ref_regions()->end_join();
      }
    }
    keyed.reset();
    if (borrow_aborted()) {
      return;
    }
    if (!joined) {
      continue;
    }
    if (share &&
        !entry[at]) {  // sp6i (D422): the owner head's anticipated phis
      if (const auto* owned = share->owned(at)) {
        for (const int symbol : *owned) {
          if (joined->local(symbol)) {
            auto& references = joined->local_mut(symbol).value.references;
            references.anticipate(at, symbol);
            note_holder(references, symbol, Agni::Borrow::NoteSite::JoinLocal);
          }
        }
      }
    }
    if (entry[at]) {
      const SiteScope edge_scope(Site::edge);
      if (*entry[at] == *joined) {
        continue;
      }
    }
    entry[at] = std::move(joined);
    ++forward_runs;
    const auto at_succs = graph.block_successors(at);
    forward_steps += block.step_count;
    transfer(graph, block, *entry[at], outs[at]);
    if (borrow_aborted()) {
      return;
    }
    for (size_t i = 0; i < at_succs.size(); ++i) {
      if (outs[at][i]) {
        enqueue(at_succs[i]);
      }
    }
  }
  if (!borrow_aborted() && oracle_first && !oracle.empty()) {
    oracle_verify(graph, entry, oracle);
  }
  if (oracle_sink) {
    *oracle_sink = std::move(entry);
  }
}

std::vector<std::optional<State>> BorrowChecker::oracle_pass(
    const State& start) {
  // On the meter with the body's budget (unbounded otherwise on the E0002
  // shapes); the units it spends are taken back after. Out of budget -> no
  // oracle.
  const uint64_t work = borrow_work();
  const auto sites = site_units();
  State eager = start;
  std::vector<int> ids;
  eager.for_each_local([&](int id, const Local&) { ids.push_back(id); });
  for (const int id : ids) {
    auto& references = eager.local_mut(id).value.references;
    references = references.frozen();
  }
  BorrowFacts* facts = borrow_facts_sink();
  const size_t moves = facts ? facts->moves.size() : 0;
  const size_t uses = facts ? facts->uses.size() : 0;
  const size_t diagnostics = source.m_Diagnostics.size();
  const auto counters = std::tuple(
      forward_runs, forward_steps, forward_scans, prune_scans, end_locals,
      phase2_runs, validations, exit_hits, exit_misses, revive_count(), scope);
  std::vector<std::optional<State>> entries;
  bool missed = false;
  auto index = place_index;
  auto origins = returned_origins;
  // exit_drop (the only exit_memo writer) is the sparse engine's: the dense
  // pass leaves it
  const size_t memo_size = exit_memo.size();
  const uint64_t memo_ids = exit_memo_ids;
  const size_t loan_mark = loans.size();
  struct Dense {
    BorrowChecker& self;
    RefRegions* regions = std::exchange(ref_regions(), nullptr);
    bool masked = std::exchange(stale_masked(), false);
    explicit Dense(BorrowChecker& self, std::vector<std::optional<State>>& sink)
        : self(self) {
      self.engine = Agni::Borrow::Engine::Dense;
      self.oracle_sink = &sink;
    }
    Dense(const Dense&) = delete;
    Dense& operator=(const Dense&) = delete;
    ~Dense() {
      self.engine = Agni::Borrow::Engine::Sparse;
      self.oracle_sink = nullptr;
      ref_regions() = regions;
      stale_masked() = masked;
    }
  };
  {
    // sp6h: its memo fills (set unions / differences) are taken back with its
    // units.
    const borrow_undo::MemoUndoScope undo;
    const Dense scope_dense(*this, entries);
    forward(std::move(eager));
    if (borrow_abort() == BorrowAbort::work_budget) {
      borrow_abort() = BorrowAbort::none;
      entries.clear();
    } else if (borrow_abort() == BorrowAbort::addressed_miss) {
      borrow_abort() = BorrowAbort::none;
      entries.clear();
      missed = true;
    } else if (borrow_abort() == BorrowAbort::stopped) {
      entries.clear();
      if (source.m_Diagnostics.size() > diagnostics &&
          source.m_Diagnostics.back().m_Code == "E9000") {
        // Internal error propagates with recorded diagnostics intact.
        return entries;
      }
      borrow_abort() = BorrowAbort::none;
    }
  }
  if (!missed) {
    borrow_work() =
        work;  // a miss keeps them: the partial before the rerun (D403)
    site_units() = sites;
  }
  std::tie(forward_runs, forward_steps, forward_scans, prune_scans, end_locals,
           phase2_runs, validations, exit_hits, exit_misses, revive_count(),
           scope) = counters;
  region_checks = true;
  source.m_Diagnostics.erase(
      source.m_Diagnostics.begin() + static_cast<std::ptrdiff_t>(diagnostics),
      source.m_Diagnostics.end());
  if (facts) {
    facts->moves.erase(
        facts->moves.begin() + static_cast<std::ptrdiff_t>(moves),
        facts->moves.end());
    facts->uses.erase(facts->uses.begin() + static_cast<std::ptrdiff_t>(uses),
                      facts->uses.end());
  }
  if (missed) {
    // D188: record addressed miss after restoring oracle state so check_body
    // reruns the body dense now, not over the oracle's partial state.
    borrow_abort() = BorrowAbort::addressed_miss;
    return entries;
  }
  place_index = std::move(index);
  returned_origins = std::move(origins);
  if (exit_memo.size() != memo_size || exit_memo_ids != memo_ids) {
    fail_borrow(
        source, "E9000",
        "internal error: the dense oracle pass wrote the exit memo",
        function.span);
    return entries;
  }
  oracle_loans =
      std::min(oracle_loans, loan_mark);  // a later forward() keeps the marks
  oracle_indexed.resize(loans.size() - oracle_loans, false);
  return entries;
}

void BorrowChecker::oracle_verify(
    const borrow_cfg::Forward& graph,
    const std::vector<std::optional<State>>& entry,
    const std::vector<std::optional<State>>& oracle) {
  MeterPause pause;
  auto fail = [&](uint32_t at, int id) {
    fail_borrow(
        source, "E9000",
        "internal error: sparse engine differs from the dense oracle "
        "at block " +
            std::to_string(at) + " for symbol " + std::to_string(id),
        function.span);
  };
  // Field by field (a Local copy per check cost more than the passes): every
  // Local and Value field, references materialized.
  auto same = [](const Local& a, const Local& b) {
    const Value& x = a.value;
    const Value& y = b.value;
    return a.status == b.status && a.scope == b.scope &&
           a.task_executor == b.task_executor &&
           a.pending_results == b.pending_results &&
           a.moved_fields == b.moved_fields && a.move_site == b.move_site &&
           x.absences == y.absences && x.moves == y.moves &&
           x.results == y.results && x.tags == y.tags &&
           x.terminal == y.terminal &&
           x.references.frozen() == y.references.frozen() && a.type == b.type;
  };
  for (uint32_t at = 0; at < graph.blocks.size() && at < oracle.size(); ++at) {
    if (borrow_aborted()) {
      return;
    }
    const bool mine = entry[at] && entry[at]->reachable();
    const bool theirs = oracle[at] && oracle[at]->reachable();
    if (mine != theirs) {
      fail(at, -1);
      return;
    }
    if (!mine) {
      continue;
    }
    uint32_t point = borrow_ssa::none;
    for (const auto& step : graph.block_steps(at)) {
      point = record_point(step);
      if (point != borrow_ssa::none) {
        break;
      }
    }
    if (point == borrow_ssa::none) {
      continue;
    }
    auto compare = [&](const State& a, const State& b) {
      a.for_each_local([&](int id, const Local& local) {
        if (borrow_aborted() || !liveness->live(id, point)) {
          return;
        }
        const Local* other = b.local(id);
        if (!other || !same(local, *other) ||
            policy.m_Fault == Agni::Borrow::Fault::Oracle) {
          fail(at, id);
        }
      });
    };
    compare(*entry[at], *oracle[at]);
    if (borrow_aborted()) {
      return;
    }
    compare(*oracle[at], *entry[at]);
  }
}

void BorrowChecker::compute_liveness() {
  SiteScope site_scope(Site::edge);
  borrow_cfg::build_into(*function.body, cfg);
  // D401: a reference parameter's signature loans root at the parameter, so a
  // reborrow through it takes a loan there; A holds those parameters too.
  auto& addressed = cfg.addressed;
  for (const auto& parameter : function.parameters) {
    if (parameter.type.contains_borrow()) {
      addressed.insert(std::lower_bound(addressed.begin(), addressed.end(),
                                        parameter.symbol),
                       parameter.symbol);
    }
  }
  addressed.erase(std::unique(addressed.begin(), addressed.end()),
                  addressed.end());
  if (engine == Agni::Borrow::Engine::Sparse &&
      policy.m_Fault == Agni::Borrow::Fault::Addressed) {
    addressed.clear();  // test fault: A = {} (D188)
  }
  liveness.emplace(cfg, charge);
  const auto& work = liveness->work;
  if (liveness_work_report()) {
    std::cerr << "liveness-work " << function.name << " blocks=" << work.blocks
              << " instructions=" << work.instructions
              << " loops=" << work.loops << " visits=" << work.visits
              << " transfers=" << work.transfers
              << " intervals=" << work.intervals << " deaths=" << work.deaths
              << " versions=" << work.versions << " phis=" << work.phis
              << " units=" << work.units << " exit_rows=" << work.exit_rows
              << " exit_points=" << work.exit_points << "\n";
  }
  if (!borrow_aborted() && close_check()) {
    liveness->check();
  }
}

void BorrowChecker::analyse() {
  // Sized before anything here can throw (liveness internal errors, the meter):
  // the E0210 destructor pass indexes [0] of every body, a failed one too.
  // Cancellation replay must preserve the transitive replacement facts
  // computed from the original bodies.
  if (!cancellation) {
    function.replaces_parameters.assign(function.parameters.size(), false);
    function.replacement_spans.resize(function.parameters.size());
    function.replacement_calls.clear();
  }
  compute_liveness();
  if (borrow_aborted()) {
    return;
  }
  State state;
  carried_parameters.clear();
  carried_nested.clear();
  value_loan_parameter.clear();
  borrowed_carried.clear();
  returned_input_of.clear();
  generic_results.storage(function.result);
  for (size_t index = 0; index < function.parameters.size(); ++index) {
    if (borrow_aborted()) {
      return;
    }
    const auto& parameter = function.parameters[index];
    generic_results.storage(parameter.type);
    if (borrow_aborted()) {
      return;
    }
    parameter_roots[Root::parameter(parameter.symbol)] = index;
    auto value = unknown(parameter.type);
    if (borrow_aborted()) {
      return;
    }
    if (cancellation) {
      check_rollback(parameter.type, value.results, parameter.span, before_poll,
                     parameter.symbol);
      if (borrow_aborted()) {
        return;
      }
    }
    if (parameter.type.contains_borrow()) {
      std::vector<std::pair<Projection, Type::Form>> paths;
      borrow_paths(parameter.type, {}, paths);
      if (borrow_aborted()) {
        return;
      }
      // R4b b6: a ref struct's borrowed fields name distinct referents (the
      // caller made them non-conflicting), so each loan roots at its own field
      // path.
      const bool fields = parameter.type.contains_ref_struct();
      for (auto& [at, kind] : paths) {
        Path path{Root::parameter(parameter.symbol),
                  fields ? at : Projection{}};
        int id = next_loan(parameter.span);
        if (borrow_aborted()) {
          return;
        }
        add_loan(
            {std::move(path), kind == Type::MutableReference, parameter.span},
            true);
        if (borrow_aborted()) {
          return;
        }
        value_loan_parameter[id] = index;
        value.references.add({id, {id}, std::move(at)});
      }
    }
    if (parameter.type.reference() &&
        parameter.type.element->contains_borrow()) {
      // R4b b7 (D745): `self: &mut Tokens` -- the referent's loans are distinct
      // referents reached through the parameter's loan (their parent), so
      // reading `self.p` yields them and the outer loan never conflicts with
      // them.
      if (value.references.empty()) {
        return;
      }
      const int outer = value.references.def().begin()->loan;
      std::vector<std::pair<Projection, Type::Form>> inner;
      borrow_paths(*parameter.type.element, {}, inner);
      if (borrow_aborted()) {
        return;
      }
      auto& carried = carried_parameters[parameter.symbol];
      const auto child = [&](int parent, int id) {
        if (child_edges
                .insert((static_cast<uint64_t>(static_cast<uint32_t>(parent))
                         << 32) |
                        static_cast<uint32_t>(id))
                .second) {
          loan_children[parent].push_back(id);
        }
      };
      for (auto& [at, kind] : inner) {
        Projection fields{carried_loans};
        fields.insert(fields.end(), at.begin(), at.end());
        const bool exclusive = kind == Type::MutableReference &&
                               parameter.type.form == Type::MutableReference;
        int id = next_loan(parameter.span);
        if (borrow_aborted()) {
          return;
        }
        add_loan({{Root::parameter(parameter.symbol), fields},
                  exclusive,
                  parameter.span},
                 true);
        if (borrow_aborted()) {
          return;
        }
        child(outer, id);
        // DF.3b slice 5 (D767): a reference field whose referent carries loans
        // (`f: &F` / `f: &mut F` in a closure env) gets a second carried level.
        const Type& held = reference_type(*parameter.type.element, at);
        if (borrow_aborted()) {
          return;
        }
        if (held.reference() && held.element->contains_borrow()) {
          std::vector<std::pair<Projection, Type::Form>> nested;
          borrow_paths(*held.element, {}, nested);
          if (borrow_aborted()) {
            return;
          }
          for (auto& [below, form] : nested) {
            Projection deeper = fields;
            deeper.push_back(carried_loans);
            deeper.insert(deeper.end(), below.begin(), below.end());
            int inner_id = next_loan(parameter.span);
            if (borrow_aborted()) {
              return;
            }
            add_loan({{Root::parameter(parameter.symbol), std::move(deeper)},
                      exclusive && form == Type::MutableReference,
                      parameter.span},
                     true);
            if (borrow_aborted()) {
              return;
            }
            child(id, inner_id);
            carried_nested[parameter.symbol].push_back(
                {at, {inner_id, {inner_id, id, outer}, std::move(below)}});
          }
        }
        carried.push_back({id, {id, outer}, std::move(at)});
      }
    }
    store(state, parameter.symbol, parameter.type, std::move(value), scope,
          parameter.span);
    if (borrow_aborted()) {
      return;
    }
    if (index == 0 && function.linear_consumer) {
      // DF.4a (D-DF2): a consumer ends `self` (its success exits drop it
      // normally); obligations its fields hold stay.
      auto& pending = state.local_mut(parameter.symbol).pending_results;
      expand_toward(pending, {}, true);
      pending.erase_if([](const Projection& at) { return at.empty(); });
    }
  }
  forward(std::move(state));
  if (borrow_aborted()) {
    return;
  }
  if (liveness_work_report()) {
    std::cerr
        << "forward-work " << function.name << " runs=" << forward_runs
        << " steps=" << forward_steps << " scans=" << forward_scans
        << " prune_scans=" << prune_scans << " end_locals=" << end_locals
        << " phase2=" << phase2_runs << " validations=" << validations
        << " units=" << borrow_work() << " tables="
        << id_table.footprint() + loan_table.footprint() +
               place_index.footprint() + exit_memo_ids +
               region_table.footprint() + permit_memo.size() +
               escape_memo.size()
        << " regions=" << region_table.footprint() << " exit_hits=" << exit_hits
        << " exit_misses=" << exit_misses << " revives=" << revive_count()
        << " addressed_misses=" << addressed_misses
        << " static_defs=" << static_def_count << " pools="
        << id_table.footprint() + loan_table.footprint() +
               place_index.footprint()
        << " dovetail_h=" << dovetail_counts().h
        << " dovetail_c=" << dovetail_counts().c
        << " dovetail_cut_units=" << dovetail_counts().cut_units
        << " shared_joins=" << shared_joins << " oracle_runs=" << oracle_runs
        << " site_other=" << site_units()[static_cast<size_t>(Site::other)]
        << " site_version=" << site_units()[static_cast<size_t>(Site::version)]
        << " site_edge=" << site_units()[static_cast<size_t>(Site::edge)]
        << " site_interval="
        << site_units()[static_cast<size_t>(Site::interval)]
        << " site_region=" << site_units()[static_cast<size_t>(Site::region)]
        << " site_hashcons_nodes="
        << id_table.footprint() + loan_table.footprint() << "\n";
    dovetail_counts() = {};
  }
}

}  // namespace Agni::borrow_internal
