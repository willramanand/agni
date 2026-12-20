#ifndef AGNI_SRC_BORROW_ENGINE_H_
#define AGNI_SRC_BORROW_ENGINE_H_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "borrow/flow_state.h"
#include "borrow/loan_set.h"
#include "borrow/options.h"
#include "borrow/places.h"
#include "borrow/receiver_views.h"
#include "borrow/static_defs.h"
#include "borrow/tables.h"
#include "borrow/work.h"
#include "borrow_cfg.hpp"
#include "borrow_place.hpp"
#include "borrow_results.hpp"
#include "borrow_sparse.hpp"
#include "borrow_ssa.hpp"
#include "diagnostic_rules.hpp"
#include "diagnostics/diagnostic.h"
#include "model/ast.h"
#include "model/declarations.h"
#include "model/function.h"
#include "model/program.h"
#include "model/type.h"
#include "sema/linear.h"
#include "source/source_file.h"
#include "source/span.h"

namespace crux::borrow_internal {

// One engine run borrows its program, function, source and receiver index.
// The table slot owns the per-run scratch state. Its pools outlive the
// handles below and are bound to the calling thread only within run().
class BorrowChecker {
    BorrowTablesSlot tables_slot;
    BorrowTables& tables = tables_slot.get();
    Source& source;
    Function& function;
    Program& program;
    const ReceiverViewLookup* receiver_views = nullptr;
    const Expr* current_call = nullptr;
    size_t current_unit = SIZE_MAX;
    borrow_results::Body generic_results;
    std::unordered_map<int, Type> widened_types;
    // The body's interned tables (sp2), freed with the checker: pools first, so every set below
    // refers into them.
    borrow_place::IdPool id_table{charge};
    LoanPool loan_table{charge};
    // sp6e2: the sparse engine's loan regions (RefSet handles point into it); empty when dense.
    RefRegions region_table{charge};
    std::vector<Loan>& loans = tables.loans;
    // Per-place loan index: loans counted {all, exclusive} per place node. A place conflicts only
    // with a loan that overlaps it, so access() skips the live-loan scan when no loan that could
    // conflict overlaps the place; without this, a call passing n references costs O(n^2).
    borrow_place::PlaceIndex place_index{charge, returned_origin};
    // `signature`: a reference parameter's own loans (analyse), whose root is not a `&` site.
    void add_loan(Loan loan, bool signature = false);
    std::map<const Expr*, std::map<std::pair<Path, bool>, int>>& identities = tables.identities;
    // L8 (D649): the places a `&mut` scrutinee designates, per guarded arm. A guard may read them
    // but not write or `&mut`-borrow them: a false guard falls through to later arms that bind
    // payload fields by the variant the scrutinee held when it was dispatched.
    std::unordered_map<const MatchArm*, std::vector<Path>>& guard_frozen = tables.guard_frozen;
    // D410: loans from oracle_loans on were taken by the oracle pass; oracle_indexed marks those
    // the sparse pass has put back in the place index (restored to before the oracle).
    size_t oracle_loans = SIZE_MAX;
    std::vector<bool> oracle_indexed;
    std::map<const Expr*, size_t>& returned_origins = tables.returned_origins;
    std::unordered_map<Root, int, RootHash>& root_scopes = tables.root_scopes;
    std::unordered_set<Root, RootHash>& temporary_resources = tables.temporary_resources;
    std::unordered_set<Root, RootHash>& temporary_roots = tables.temporary_roots;
    std::unordered_map<Root, uint64_t, RootHash>& temporary_full_expr = tables.temporary_full_expr;
    uint64_t next_full_expr = 1;
    std::vector<uint64_t> active_full_exprs;
    std::unordered_map<Root, size_t, RootHash>& parameter_roots = tables.parameter_roots;
    // R4b b7 (D745): per `&R` parameter symbol, the references its referent carries (`at` = the
    // borrowed field path inside R); each loan is a child of the parameter's own loan.
    std::unordered_map<int, std::vector<Reference>>& carried_parameters = tables.carried_parameters;
    // R4-5 (D1025): each by-value parameter loan (made at entry) -> its parameter index.
    std::unordered_map<int, size_t>& value_loan_parameter = tables.value_loan_parameter;
    // DF.3b slice 5 (D767): the second carried level. Per `&R` parameter symbol, for each
    // reference field of R whose referent carries loans (`f: &F`, F a `ref` parameter), the
    // referent's loans at {parameter, [carried_loans, field.., carried_loans, at..]}, each a child
    // of that field's carried loan. `first` = the reference field's path inside R.
    std::unordered_map<int, std::vector<std::pair<Projection, Reference>>>& carried_nested =
        tables.carried_nested;
    // R4b b7: per loan of a `&t` borrow of a ref struct local, the references t carried then.
    std::unordered_map<int, std::vector<Reference>>& borrowed_carried = tables.borrowed_carried;
    // DF.3c slice 3 (K16a): per call-result loan, the input loan it was taken below (-1 when
    // more than one), so a store can tell a split of the moved-out view from a reborrow.
    std::unordered_map<int, int>& returned_input_of = tables.returned_input_of;
    std::set<ReplacementCall>& replacement_edges = tables.replacement_edges;
    const Stmt* registering_defer = nullptr;
    // R8.3 (S2): one hold site per `Scope.start` call (the Deferred join key), made on first use.
    std::unordered_map<const Expr*, S>& spawn_sites = tables.spawn_sites;
    // Holders prune() dropped while the right operand of `&&` / `||` / `??` ran (null otherwise).
    // The a3 graph has no block for the operand, so its join (unite of the left state, which
    // still holds them) gets no edge-death row: the logged ids become prune candidates again.
    std::vector<int>* prune_log = nullptr;
    // R4-5 slice 3 (D1031): per fresh arena place dereferenced by the current place walk, the
    // loans its pointer carried (marker stripped). Cleared around each value read / reborrow.
    std::vector<std::pair<Path, std::vector<Reference>>> deref_carried;
    struct DefaultUnionOrigin {
        std::string callee_name;
        std::vector<std::string> borrowed_params;
        std::string conflicting_param;
        size_t callee_unit = SIZE_MAX;
        Span callee_span{};
    };
    std::unordered_map<int, DefaultUnionOrigin> default_union_loans;
    struct ReborrowHolders {
        std::vector<Access> places;
        size_t held_limit = 0;
        Span span{};
        const Expr* site = nullptr;
    };
    ReborrowHolders* reborrow_holders = nullptr;
    // test hook counters (forward-work line)
    uint64_t forward_runs = 0, forward_steps = 0, forward_scans = 0, prune_scans = 0;
    uint64_t exit_hits = 0, exit_misses = 0, addressed_misses = 0;
    // sp6d5 exit memo (D185): per (loop h, canonical exit point c, D187) the full_plain(h)
    // symbols dead at c, one interned set. The sparse engine drops a plain holder from the index
    // only (D186), so a loop exit's plain drops are one set minus: a miss walks full_plain(h) once
    // (1 unit per id), a hit costs 1 unit. Belongs to the body's checker (freed with it); one
    // entry per charged miss, so O(source) under the budget.
    std::unordered_map<uint64_t, IdSet>& exit_memo = tables.exit_memo;
    uint64_t exit_memo_ids = 0; // ids held by exit_memo (an empty entry counts 1): `tables`
    // sp6f H side (D414): a region's permit union (every reference's permits), valid while the
    // region's generation is unchanged. 1 unit per entry made (+ the references unioned), 1
    // per hit; one entry per region (<= regions, `tables`), freed with the checker.
    std::unordered_map<RefRegions::Handle, PermitEntry>& permit_memo = tables.permit_memo;
    // sp6g C side (sp6 §6): the reverse indexes the candidate-first query walks. A reference's
    // permits are the borrowed place's permits + its own loan (`borrow`), so `loan_children[p]`
    // (every loan taken through a place permitting p) + p are the loans whose references can
    // permit p. `loans_by_root`: loan ids per root (add_loan). `loan_bases`: loan -> the base
    // regions holding a reference to it, indexed from `made_bases()` as they come
    // (`bases_indexed`). All O(source), freed with the checker. Filled only in a sparse body:
    // `loans_by_root` is guarded in add_loan, and the region table (whose `made_bases()` and
    // `Region::ups` the others read) is installed only for the sparse engine (`Symbolic`).
    std::unordered_map<Root, std::vector<int>, RootHash>& loans_by_root = tables.loans_by_root;
    std::unordered_map<int, std::vector<int>>& loan_children = tables.loan_children;
    std::unordered_set<uint64_t>& child_edges = tables.child_edges;
    std::unordered_map<int, std::vector<RefRegions::Handle>>& loan_bases = tables.loan_bases;
    size_t bases_indexed = 0;
    // Fault::close (sp6g3 review nit): only the body's first escaping store (by span start) skips
    // its E0204, so the fault never hides a later store's own escape. Keyed on span.start alone:
    // a BorrowChecker checks one function, and a fixpoint revisits the same store at the same
    // span, so one start names one store site.
    std::optional<size_t> close_fault_store;
    // sp6f2 (sp6 §6): a region's escape summary for the store / match / defer checks: the
    // deepest root scope its loans borrow from and whether any borrows a temporary resource /
    // root. Valid while the region's generation and `scope_version` (bumped when root_scopes
    // or the temporary sets change) are unchanged; same charges + bound as permit_memo.
    std::unordered_map<RefRegions::Handle, EscapeEntry>& escape_memo = tables.escape_memo;
    uint64_t scope_version = 0;
    // Sparse engine phases (history.md#borrow-sparse sp6 §4, D161 D162): phase 1 = the worklist
    // with the Check-tagged checks off (access conflicts, close / store / return / match / defer
    // E0204-E0902 per reference); phase 2 = one RPO pass over the fixpoint entries, checks on.
    // Dense keeps them on throughout. phase2_runs = phase-2 block runs, validations = phase-2
    // passes whose outs differed from phase 1 (stale snapshot: phase 1 resumes; eager = 0).
    bool region_checks = true;
    Engine engine; // this run's engine: check_body replays a sparse reject with the dense one
    // The engine the body runs under (the D188 A guard): `engine` reads dense while the
    // oracle-first crosscheck runs its dense pass inside a sparse body (D410).
    Engine body_engine;
    // D410: the dense oracle pass hands its fixpoint block entries out here (eager sets).
    std::vector<std::optional<State>>* oracle_sink = nullptr;
    uint64_t spent; // units on the meter when run() starts (a replay's sparse run)
    uint64_t phase2_runs = 0, validations = 0;
    borrow_cfg::Graph& cfg = tables.cfg;          // outlives `liveness`, which points into it
    std::optional<borrow_ssa::Liveness> liveness; // built by compute_liveness
    // sp6h static-defs hook (CROSSCHECK): the running forward pass's rows, the write log the
    // hook installs per block transfer and the rows' total.
    const StaticDefs* step_defs = nullptr;
    borrow_sparse::WriteLog static_log;
    uint64_t static_def_count = 0;
    uint64_t shared_joins = 0; // sp6i (D422): head joins keyed by an owner head
    uint64_t oracle_runs = 0;  // D410 oracle passes run (forward-work line: tests see it ran)
    size_t end_locals = 0;     // most locals still in a state when the body ends or returns
    int scope = 0;
    bool checking_guard = false;
    bool cancellation = false;
    // Set by `move` for its projected operand: that place evaluation consumes its obligations.
    bool consume_next = false;
    // DF.2b (D759): while the value of `place = value` with `place` reached through a reference
    // is evaluated, the place and value; `restore_moved` once its one `move place` ran.
    const Expr* restore_place = nullptr;
    const Expr* restore_value = nullptr;
    const std::vector<Access>* restore_targets = nullptr;
    bool restore_moved = false;

    // Every result position of `type` below `prefix`; `one_level` stops after one level and
    // summarizes each child (expanding a summary where a projection needs it).
    void result_paths(const Type& type, Projection prefix, Facts<Projection>& paths,
                      bool one_level = false) const;
    void descend(const Type& type, Projection prefix, Facts<Projection>& paths,
                 bool one_level) const {
        if (one_level) {
            summarize(type, std::move(prefix), paths);
        } else {
            result_paths(type, std::move(prefix), paths);
        }
    }
    // Types named by summaries, indexed in first-use order (deterministic within a body).
    std::vector<const Type*>& summary_types = tables.summary_types;
    std::unordered_map<const Type*, size_t>& summary_index = tables.summary_index;
    void summarize(const Type& type, Projection prefix, Facts<Projection>& paths) const;
    // The type at `path[from..]` below `type`, or null when the path leaves its value.
    const Type* type_at(const Type& type, const Projection& path, size_t from) const;
    // DF.4a: whether obligation position `path` below `type` is (or, a summary, holds) a result
    // (E0301, pending on every exit) rather than only linear values (E0208, success exits).
    bool result_position(const Type& type, const Projection& path) const {
        if (summary(path)) {
            return summary_types[path.back()]->contains_result();
        }
        const Type* at = type_at(type, path, 0);
        return !at || at->form == Type::Result;
    }
    bool any_result(const Type& type, const Facts<Projection>& paths) const {
        for (const auto& path : paths) {
            if (result_position(type, path)) {
                return true;
            }
        }
        return false;
    }
    // A latent result imposes a condition on its parameter at a loss site.
    // A linear root is its own position. Its fields have separate paths.
    bool abandon_path(const Type& type, const Projection& path) {
        const auto* at = summary(path) ? summary_types[path.back()] : type_at(type, path, 0);
        if (!at) {
            return true;
        }
        if (summary(path) || at->form == Type::Parameter) {
            generic_results.abandon(*at);
        }
        return at->contains_linear();
    }
    bool abandon_paths(const Type& type, const Facts<Projection>& paths) {
        if (function.generics.empty()) {
            return !paths.empty();
        }
        bool linear = false;
        for (const auto& path : paths) {
            linear |= abandon_path(type, path);
        }
        return linear;
    }
    // Is the element represented in the projection tree? A visible field
    // already has precise facts (e.g. a known-empty optional). A raw pointer
    // to an allocation and the contents of Uninit have no such projection.
    bool has_element_projection(const Type& owner, const Type& element) const;
    // Recover the binding only on failure. The pending paths belong to this local,
    // but its current contents need not be the value from the initializer.
    void binding_origin(DiagnosticFacts& facts, int id, const char* subject) const;
    struct CancellationPoint {
        const char* description;
        const char* operation;
        bool suspension;
    };
    static constexpr CancellationPoint on_await{"at `await`", "await", true};
    static constexpr CancellationPoint before_poll{"before the first poll", "cancel-before-poll",
                                                   false};
    // A path can name a particular linear root or summarize many possible
    // obligations in an unexamined payload. Visit each summarized type once,
    // even when many fields share it. A cleanup flag on some other field does
    // not give this root a rollback destructor.
    void check_rollback(const Type& type, const Facts<Projection>& pending, Span span,
                        CancellationPoint point, int id) const;
    // E0208 at an exit or overwrite that would end the linear value(s) pending in `local`.
    void fail_linear(const Local& local, std::string_view what, Span span, int id,
                     std::string operation);
    // Positions below `prefix`, re-rooted there; a summary above it yields the summary of the
    // projected type.
    Facts<Projection> project_results(const Facts<Projection>& paths,
                                      const Projection& prefix) const;
    // Expands, one level at a time, every summary whose base lies above `prefix` (or at it, when
    // `inclusive`), so positions at and below `prefix` are listed apart from their siblings.
    void expand_toward(Facts<Projection>& paths, const Projection& prefix, bool inclusive) const;
    void replace_results(Facts<Projection>& paths, const Projection& prefix,
                         const Facts<Projection>& replacement) const {
        expand_toward(paths, prefix, false);
        replace(paths, prefix, replacement);
    }
    Value unknown(const Type& type) const {
        auto value = basic_value(type);
        summarize(type, {}, value.results);
        // One summary per result-bearing type (D105), not 2^depth positions.
        charge(facts(value) + words(value.results));
        return value;
    }
    // D1031 / D1034: below a place the current walk reached by dereferencing a pointer that
    // carries its referent's loans (a fresh arena place, an `ArenaList.get` element), those
    // loans relative to `fields`; nullopt when no recorded dereference reached it.
    std::optional<std::vector<Reference>> recorded_carried(const Root& root,
                                                           const Projection& fields) const;
    // R4b b7 (D745): the references the ref struct at `path` carries below `extra` (`at`
    // relative to that field): a local's stored value, or a `&R` parameter's carried loans.
    // nullopt = the referent's loans are unknown (a returned origin, a deeper carried level).
    std::optional<std::vector<Reference>> carried_references(const State& state, const Path& path,
                                                             const Projection& extra,
                                                             const Type& type) const;
    // R4b b7: a `from p.field` call's returned input = the loans that field carries: of a
    // by-value ref struct argument, its references at the field; of a `&R` argument, the
    // referent's carried loans there.
    // DF.2 (D128, D745): a borrow stored through a reference to a ref struct
    // (`self.rest = self.rest.slice(1, n)`) may carry only loans the referent already holds at
    // that field position, so the caller's view of the referent's loans never grows. Any other
    // loan (another input's, a local's, a fresh reborrow of the field itself) is E0204.
    void same_loan_store(const Expr& place, const std::vector<Access>& targets, const Value& value,
                         const State& state, Span span) const;
    // SA.12 (D-C314, was D775 for `memory::replace` only): a call whose callee may store a `T`
    // into `*dest` (`dest: &mut T`, a signature StorePlan) is the store `*dest = value` at the
    // caller (bodies of the shape move bitwise, unseen by the checker). `*dest` a caller local
    // place: store_into_local. Otherwise the caller keeps its view of what `*dest` carries, so
    // as in same_loan_store (D758) every stored loan must be one `*dest` already holds at the
    // same position (or a split of it, returned_below); a `T from dest` result (the old value)
    // takes those held loans (a carried path, see field_references), so it never outlives what
    // `*dest` borrowed.
    void same_loan_call_store(const Expr& e, const Reference& target, const Type& referent,
                              const LoanSet& stored, Span span, const State& state) const;
    // SA.12 (D-C314 rule 2): `*dest` is the caller local place `path`: it takes the stored
    // loans beside its own (weak update: the callee may also not store), and its variant facts
    // at and below the place become unknown, as an assignment of an unknown value there would.
    void store_into_local(const Path& path, const LoanSet& stored, State& state);
    // The callee may select any subplace of its published sources. Each borrowed
    // field therefore retains the whole returned loan. Compute positions at the use
    // type, as a ref enum can hold a reference to a different borrowed record.
    std::vector<Reference> shared_fields(const Reference& reference, const Type& type) const {
        std::vector<std::pair<Projection, Type::Form>> paths;
        borrow_paths(type, {}, paths);
        std::vector<Reference> result;
        result.reserve(paths.size());
        for (auto& path : paths) {
            result.push_back({reference.loan, reference.permits, std::move(path.first)});
        }
        return result;
    }
    // SA.12 (D-C314 rule 1): the loans source argument `kind` may deliver as a `T`: by value
    // its own; `&T` / `&mut T` its referent's carried loans (E0902 when unknown, as for a
    // `from p.field` result). Other shapes: every loan it carries (refused by the caller).
    LoanSet store_source_loans(const Expr& arg, StoreInto::Kind kind, const Value& argument,
                               const State& state) const;
    // R4-5 (D1025): the index of the parameter whose referent `path` names directly (no reference
    // field, owner or call-origin step on the way), if any.
    std::optional<size_t> direct_parameter(const Path& path) const;
    // R4-5 (D1025, the D-C316 callee relaxation for container stores): this function's own
    // signature makes `dest` a `whole` store target of by-value `T` sources, so its callers
    // account for every loan such a source carries (D1023 placement). Storing one of those
    // anywhere into `*dest` needs no check here. Only the parameter's own entry loans count:
    // a reborrow or split of one leaves the source usable here, an alias of what is stored.
    bool relaxed_store(size_t dest, int loan) const;
    // R4-5 (D1018, D1023-D1025): a `whole` store plan entry (`ArenaList.push`, a container store).
    // A local dest takes the loans at its root (opaque list) or at each of its referent's
    // borrow positions (any field may hold them). A dest that is this function's own parameter
    // takes the loans its signature covers (relaxed_store) and, for the opaque list, loans the
    // list already holds at any position; other loans follow the same-loan store (E0204).
    void whole_store_call(const Expr& e, const StoreInto& entry, const Type& referent,
                          const LoanSet& loans_in, const LoanSet& targets, State& state);
    // SA.12 (D-C314 rules 2-3, D-C315): run a call's store plan once its arguments are
    // evaluated. `stored[i]` / `dests[i]` = argument i's source loans / references. Returns the
    // loans stored into the `T from d` result's dest (what `*d` may hold after the call).
    LoanSet store_call(const Expr& e, const std::vector<LoanSet>& stored,
                       const std::vector<LoanSet>& dests, State& state);
    // DF.3c slice 3 (K16a): `loan` was taken by `from` calls directly on `held` itself (each
    // link a call result whose one input loan is the previous link, ending at `held`, e.g.
    // `(move self.rest).split_first_mut().rest` on the moved-out view): a subplace of what the
    // field already holds, so the caller's view of the referent's loans does not grow. Not a
    // fresh-loan origin (an exclusive place of its own), not a call on a reborrow of the field
    // (`self.rest[0..n].split_at_mut(1)`: its input is the reborrow's loan, not `held`).
    bool returned_below(int loan, int held) const;
    LoanSet field_references(const Expr& e, const Value& source_value, const State& state,
                             bool& field_complete) const;
    Value projection(const Value& value, const Projection& prefix, const Type& type) const;
    void borrow_paths(const Type& type, Projection prefix,
                      std::vector<std::pair<Projection, Type::Form>>& paths) const;
    const Type& reference_type(const Type& type, const Projection& path) const;
    void embed(Value& into, const Projection& prefix, const Value& payload) const;
    // F4 review: an autoref `&mut p` receiver may be two-phase (D1123) when later arguments
    // follow and the call has none of the shapes the reservation does not model. Autoref only
    // (the checker gives it its operand's span): an explicit `f(&mut x, x)` stays one phase.
    static bool autoref_two_phase(const Expr& call, const Expr& arg, bool capture) {
        return arg.kind == Expr::Borrow && arg.autoref && !arg.args.empty() && arg.args[0] &&
               call.args.size() > 1 && !call.operands_first && !capture && !call.store_into &&
               !call.scoped_spawn && arg.type.element && !arg.type.element->contains_borrow() &&
               !arg.type.element->contains_result();
    }
    // The local a call's returned borrow comes from (`f(&x)`, `x.m()`, `f(x.field)`), when
    // that local carries borrows or is borrowed; null for temporaries, globals, raw pointers.
    static const Expr* borrow_source_local(const Expr& call, size_t index);
    // `missing` (F4 review): the kinds of reference with no loan (missing_mut / missing_shared),
    // so a caller sees a possible tag dropped for a lost loan (its branch would go unchecked).
    static constexpr unsigned missing_mut = 1, missing_shared = 2;
    bool available(const Type& type, Value& value, Projection prefix = {},
                   unsigned* missing = nullptr) const;
    void filter_results(Value& value) const;
    // R4-14 (D949): a root at one of the further `from a, b` inputs.
    bool more_source_root(const Root& root) const {
        if (!function.borrow_sources_more) {
            return false;
        }
        return std::any_of(
            function.borrow_sources_more->begin(), function.borrow_sources_more->end(),
            [&](size_t i) { return root == Root::parameter(function.parameters[i].symbol); });
    }
    void verify_return(const Value& value, Span span);
    // DF.3c slice 4 (K16b / K16d, D124): a `from p.field` result through a reference on an
    // exclusive-kind loan the field carries is a split item at every caller (disjoint per call,
    // see split_origin), so it must be unreachable from `*p` after the return: the carried
    // loan itself (the view moved out) or a call result chained on it, such as
    // `(move self.rest).split_first_mut().first` (see returned_below). A borrow of the
    // field (`&mut self.rest[0]`, a shared `&self.rest[0]` from `&ItemsMut`, or a split
    // of a reborrow) stays reachable: E0204.
    void verify_split_return(const Value& value, const Parameter& parameter,
                             const std::string& name, Span span) const;
    bool match_arm_possible(const Expr& e, const MatchArm& arm, const Value& value,
                            bool has_struct_pattern) const;
    // The local a place's root names, for writing: Locals::at copies the shared trie path.
    static Local* local_at(State& state, const Path& path) {
        if (!path.root.is_local()) {
            return nullptr;
        }
        const int id = path.root.symbol();
        return state.has_local(id) ? &state.local_mut(id) : nullptr;
    }
    // Read-only: a lookup, no copy of shared nodes (reads must not unshare the CoW state).
    static const Local* local_find(const State& state, const Path& path) {
        if (!path.root.is_local()) {
            return nullptr;
        }
        return state.local(path.root.symbol());
    }
    // DF.3c slice 3 (K16a): the moved fields a place is checked against. A local's own fields;
    // a `&mut` parameter's referent (root parameter) keeps its holes, the fields moved out
    // through it, in the parameter local's list (a reference has no fields of its own, so the
    // reference local itself is never checked against them).
    static const Local* moved_owner(const State& state, const Path& path) {
        if (!path.root.is_local() && !path.root.is_parameter()) {
            return nullptr;
        }
        const auto* local = state.local(path.root.symbol());
        if (!local || path.root.is_local() == local->type.reference()) {
            return nullptr;
        }
        return local;
    }
    // A copy or move out of `e` takes the obligations below it along. Only locals hold
    // obligations: a referent reached through a reference parameter is the caller's (D148).
    void consume(const std::vector<Access>& accessed, State& state) {
        for (const auto& place : accessed) {
            if (local_find(state, place.path)) {
                replace_results(local_at(state, place.path)->pending_results, place.path.fields,
                                {});
            }
        }
    }
    // The part of a loan path that names storage of the local: a returned-borrow origin
    // stands for some subplace of what precedes it, so obligations widen to that prefix.
    static Projection obligation_prefix(const Projection& fields) {
        auto origin = std::find_if(fields.begin(), fields.end(), returned_origin);
        return Projection(fields.begin(), origin);
    }
    // `match` through a reference handles the result it designates (D148): the position at the
    // referent leaves the owner's pending set; results nested in its payloads stay there.
    void discharge(const Value& scrutinee, State& state, Span span);
    // The one local place a borrowed scrutinee designates, when its owner holds obligations.
    std::optional<Path> borrowed_referent(const Expr& e, const Value& scrutinee,
                                          const State& state) const;
    // In an arm of a borrowed match the referent holds the arm's variant: obligations under the
    // other variants' payloads do not exist there (D148). A later write re-adds what it stores.
    void narrow(const Expr& e, const MatchArm& arm, const Path& path, State& state) const;
    // See docs/architecture/local-task-results.md. A constructor proves only
    // that the private output starts empty. Never erase obligations in the op
    // or in any other field, even if a future Task layout adds more storage.
    bool fresh_task(const Type& type, const Expr& init) const;
    // Only the exact place `&mut local` (including method autoref) is tracked.
    static int borrowed_local(const Expr& arg) {
        if (arg.kind == Expr::Borrow && arg.type.form == Type::MutableReference &&
            arg.args.size() == 1 && arg.args[0]->kind == Expr::Name &&
            arg.args[0]->link_name.empty()) {
            return arg.args[0]->symbol;
        }
        return -1;
    }
    // run() ends all registrations on this executor. The pending result itself
    // stays live until take() transfers it to the caller.
    static void update_registrations(State& state, int executor, int next) {
        charge(1 + state.pending().size());
        for (const int id : state.pending()) {
            if (const auto* local = state.local(id); local && local->task_executor == executor) {
                state.local_mut(id).task_executor = next;
            }
        }
    }
    // A callee given `&mut` to result-bearing storage may store a new result there (D149): the
    // referent's obligations are pending again and its variant facts are unknown.
    void reinstate(const Path& path, const Type& referent, State& state);

    static Root local_root(int id) {
        return Root::local(id);
    }
    // A global's root: its link name interned to an index (one per name and body).
    std::unordered_map<std::string, int>& global_roots = tables.global_roots;
    std::vector<const std::string*>& global_names =
        tables.global_names; // index -> link name (keys of global_roots)
    Root global_root(const std::string& name) {
        charge(1);
        const auto [found, fresh] =
            global_roots.try_emplace(name, static_cast<int>(global_roots.size()));
        if (fresh) {
            global_names.push_back(&found->first);
        }
        return Root::global(found->second);
    }
    // D427: the static-text root (literal views' bytes) outlives the body, so a returned view
    // may borrow from it whatever the `from` input.
    bool static_text_root(Root root) const {
        if (root.is_local() || root.is_parameter()) {
            return false;
        }
        const auto index = static_cast<size_t>(root.symbol());
        return index < global_names.size() && *global_names[index] == static_text_name;
    }
    // Internal-error text: a global root keeps its link name (the pre-interning "global:name").
    std::string root_name(Root root) const {
        if (!root.is_local() && !root.is_parameter()) {
            const auto index = static_cast<size_t>(root.symbol());
            return "global:" + (index < global_names.size() ? *global_names[index]
                                                            : "#" + std::to_string(index));
        }
        return (root.is_local() ? "local:" : "parameter:") + std::to_string(root.symbol());
    }
    std::optional<size_t> whole_parameter(const Path& path, const Type& type) const;
    // Loan ids are `int` (a representation bound: one function cannot hold 2^31 borrow sites).
    // L1 slice 2: spans of `for` loop view / iterator bindings, for the E0202 note.
    std::vector<Span> for_heads;
    // HX1.2 (D1000): set while close() checks a destructor's use of the loans a value carries,
    // for the E0202 note.
    bool drop_use_note = false;
    int next_loan(Span span) const {
        if (loans.size() >= static_cast<size_t>(INT32_MAX)) {
            source.fail("E0002", "a function exceeds 2^31 - 1 loans (32-bit loan ids)", span);
        }
        return static_cast<int>(loans.size());
    }
    // A join keeps a representative move site. Do not claim it ran on every path.
    [[noreturn]] void path_move(Span span, Span moved, const std::string& message, bool field,
                                bool overwrite = false) const;
    // E0201 / E0203 on a moved whole local, with a "moved here" note at its move (R3d.5).
    [[noreturn]] void fail_local_moved(const Local& local, const std::string& message,
                                       Span span) const;
    void require_ready(const Local& local, Span span);
    // One unit per reference kept (sp3: a value can carry a reference per loan in a chain).
    // D165 (sp6e4): the sparse engine keeps one Held per value carrying its RefSet handle, 1
    // unit (a chain's retains linear); the references are read where the live loans are.
    void retain(State& state, const Value& value);
    // The live loans: every permit of a reference held by a local (not `ignore_local`, not
    // moved), a deferred call's argument or the first `held_limit` statement temporaries; `certain`
    // = those held on every path. Holders come from the holder index (state.borrowers()), not a
    // walk of every local; each holder and reference visited is one unit, the unions are the
    // pool's.
    struct Live {
        IdSet all, certain;
    };
    Live active(const State& state, int ignore_local = -1,
                std::optional<size_t> held_limit = {}) const;
    // `site`: the borrow expression this access belongs to (null for a plain access). A loan
    // taken at that same site and still live is the previous loop iteration's: one id covers
    // every iteration's loan there, so a conflict with it has lost alias identity (E0902).
    // sp6f H side (D414): the sparse engine's phase-2 query. Region handles are memoized to their
    // permit union, so a holder costs 1 unit while its region is unchanged (not 1 per
    // reference). No `certain` set: wording is a message, computed by the replay (D165).
    bool h_side() const {
        return engine == Engine::sparse && ref_regions() != nullptr;
    }
    IdSet permits_of(const RefSet& refs);
    // D432: a miss folds the region DAG (one entry per region visited, each a charged
    // unit), so a region built on memoized ones costs its own edges, not its references.
    IdSet permit_fold(RefRegions::Handle region);
    // D432: the escape summary join (OR / OR / OR / max): a region's = its parts'.
    static void join_escape(EscapeSummary& into, const EscapeSummary& from) {
        into.max_scope = std::max(into.max_scope, from.max_scope);
        into.temp_resource = into.temp_resource || from.temp_resource;
        into.temp_root = into.temp_root || from.temp_root;
        into.foreign = into.foreign || from.foreign;
    }
    // The escape summary of explicit references (one unit each): the per-reference scan.
    EscapeSummary escape_explicit(const LoanSet& refs);
    // sp6f2: the frozen region summary (memoized per handle). CROSSCHECK: == the per-reference
    // scan of the materialized set (E9000 on a difference).
    EscapeSummary escape_of(const RefSet& refs);
    IdSet active_h(const State& state, int ignore_local = -1,
                   std::optional<size_t> held_limit = {});
    // sp6g C side (sp6 §6): which candidate loans are live, candidate-first. A reference's
    // permits are its own loan + the permits of the references it was taken through (`borrow`,
    // `Access::parents`), so the references that can permit loan L hold L or a descendant of L
    // in the direct-parent child graph (`loan_children`, BFS closure). From the base regions
    // holding those loans the walk goes up the `ups` edges to a holder's region (live borrowers
    // but ignore_local / moved, deferred arguments, held values under the limit) and checks it
    // exactly (a reference permitting L). A value-less held entry is checked directly.
    // sp6g2: charged (1 per candidate, loan of the closure, region visited; materialize its own).
    // sp6g2b: a region's holders come from the region -> holders index (`Region::holders`,
    // `note_holder` at each write giving a holder a region), checked against the state, so a
    // query no longer scans every borrower / deferred argument / held value.
    struct CHolders {
        int ignore_local = -1;
        size_t held_count = 0;
    };
    CHolders c_holders(const State& state, int ignore_local, std::optional<size_t> held_limit) {
        SiteScope site_scope(Site::region);
        CHolders holders{ignore_local,
                         std::min(state.held().size(), held_limit.value_or(state.held().size()))};
        if (sparse_crosscheck()) {
            MeterPause pause;
            check_holder_index(state, holders);
        }
        return holders;
    }
    // Whether a live holder holds `at` now: a listed local still indexed (borrowers), not
    // ignored / moved, with this handle; else a deferred argument or a held value under the
    // limit with it (that list scanned only for a region listed under its key, and only after
    // the locals: a retained value is listed before the local it is stored into). 1 unit per
    // listed holder, + the list scanned.
    bool held_now(RefRegions::Handle at, const State& state, const CHolders& holders);
    // CROSSCHECK (off the meter): the index lists every live holder under its current region.
    void check_holder_index(const State& state, const CHolders& holders) const;
    void index_bases(const RefRegions& table);
    // The candidates of one query that are live, in one joint walk (each loan of the candidates'
    // closure and each region visited once per query, not once per candidate): a candidate is
    // live iff a holder's reference permits it, and that reference's loan is in the candidate's
    // closure, its region reachable up from the loan's base region.
    IdSet live_c(const std::vector<int>& candidates, const State& state, const CHolders& holders,
                 const RefRegions& table);
    // The live loans that conflict with `place`: candidates = loans on the place's root that
    // conflict and are not permitted.
    IdSet active_c(const Access& place, bool write, const State& state);
    // sp6g2 close C (`outliving_loan`): candidates = the loans on the closing roots (`close`'s
    // scope list, roots whose storage is declared at `level` or deeper); the lowest live one.
    const Loan* outliving_c(const State& state, int level, const std::vector<Root>& roots);
    // sp6g2: a direct parent of the loans taken through `place`; sparse bodies only (the set is
    // interned and charged, so the dense oracle pays nothing).
    void add_parent(Access& place, int loan) {
        if (body_engine == Engine::sparse) {
            place.parents.insert(loan);
        }
    }
    // Whether loan `id` conflicts with an access to `place` (the overlap and handle-read rules).
    bool conflicting(const Access& place, bool write, int id) const;
    void access(const Access& place, bool write, const State& state, Span span,
                const Expr* site = nullptr, const Expr* destination = nullptr);
    // HX1.2 (D1000): a use of a borrow-carrying value that may reach through the loans it carries
    // accesses each loan's place (below carried_use_origin): `write` for an exclusive loan when
    // the use may write through it. The value's own loans (several at one place: a shared and an
    // exclusive result loan of one call) and their ancestors are permitted.
    template <class References>
    void carried_access(const References& carried, bool write, const State& state, Span span) {
        const bool certain = carried.size() == 1;
        IdSet own;
        for (const auto& reference : carried) {
            own.merge(reference.permits);
        }
        for (const auto& reference : carried) {
            const auto& loan = loans.at(static_cast<size_t>(reference.loan));
            Access place{referent_path(loan, reference.loan), own, referent_mut(loan), certain};
            place.path.fields.push_back(carried_use_origin);
            add_parent(place, reference.loan);
            access(place, write && referent_mut(loan), state, span);
        }
    }
    // HX1.2 (D1000): the destructor gets the value by `&mut`, so dropping it is an exclusive use
    // of the loans it carries: a reborrow through a field that is still live (`p = &mut *t.f`
    // used after the drop) conflicts. The drop happens where a scope ends (close) and where a
    // whole local holding the value is overwritten (`g = G{..}`). `span` is the access site;
    // none = the first carried loan's span (a scope end has no statement span).
    void drop_access(const Local& local, const State& state, std::optional<Span> span) {
        if (local.status == Local::Moved || !local.type.drop_reads_loans()) {
            return;
        }
        drop_carried(local.value.references.def(), state, span);
    }
    void drop_carried(const LoanSet& carried, const State& state, std::optional<Span> span);
    [[noreturn]] void lost_result(Span span, const char* operation) const {
        diagnostic_rules::fail(
            source, diagnostic_rules::result_owner, span, unidentified_referent, operation,
            "Handle each result before joining the branches.", {},
            {{"expression", span, "the checker cannot identify one result owner here"}});
    }
    [[noreturn]] void lost_carried(Span span, const char* message, const char* operation,
                                   std::optional<Span> loan = std::nullopt) const {
        diagnostic_rules::fail(
            source, diagnostic_rules::carried_origin, span, message, operation,
            "Bind the borrowed value to a local before using it.", {},
            {{loan ? "loan" : "expression", loan.value_or(span),
              loan ? "reference taken here" : "the inner loans are unknown here"}});
    }
    std::string diagnostic_place(const Expr* named, Span span) const;
    [[noreturn]] void lost_loop_origin(Span span, Span loan, bool returned,
                                       const Expr* site = nullptr) const;
    void access_explicit(const Access& place, bool write, const State& state, Span span,
                         const Expr* site, const Expr* destination);
    // Only on the error path. Match the loan created for the receiver itself, not a loan
    // carried into another argument, a reservation, or a synthetic scoped-task hold.
    const Expr* deferred_receiver(const State& state, int id, const Loan& loan) const;
    // Only the actual receiver's access can be attributed to the imported contract.
    // A nested expression inside an argument may fail for an unrelated reason.
    void receiver_contract(Diagnostic& diagnostic, DiagnosticFacts& facts, const Expr* site) const;
    // D109: every may-conflict is E0202 (a borrow error, not "unsupported"); the message says
    // whether the loan is live on every path to the access (certain) or on some path only (a
    // loan merged at a join, or a place reached through a reference with several targets). The
    // note points at the loan. E0902 stays for lost alias identity: a conflict with the site's
    // own loop-carried loan (access `site`) and the provenance sites.
    [[noreturn]] void conflict(const State& state, int id, bool certain, bool write, Span span,
                               const Expr* site, const Expr* destination);
    // R5c.1 slice 3 (X2): a loan taken by `xs.iter()` / `xs.iter_mut()` (the receiver's span, or
    // the call's) names the live iterator and the way out.
    [[nodiscard]] std::optional<std::string> iterator_note(Span span) const;
    // `check` = false takes the loan without the conflict query: a guard's freeze loan (D649)
    // is made after the arm's payload bindings, whose loans it must not conflict with.
    Reference borrow(const Expr& point, const Access& place, bool mut, State& state,
                     bool check = true);
    // sp6g3b CROSSCHECK hook I7 (off the meter): a new reference's permits are its own loan +
    // its parents' permits, so each permitted loan is the reference's loan or an ancestor of it
    // in the child-loan graph: the form C relies on (a reference permitting L holds L or a BFS
    // descendant of L). A permit with no path down to the new loan = E9000.
    void check_permits_closure(const Reference& reference);
    // Clears the references of every holder not live at record `point` and drops it from the
    // set (history.md#borrow-sparse sp3, D155). A holder dies at its last read, on a branch edge,
    // or is never live after it got references: the candidates are the point's death list (edges)
    // and state.touched() (reads and stores since the last prune), one unit each, so the live
    // holders are not scanned again. A node with no record point (none) keeps the old rule:
    // every holder is dead there.
    // sp6d5 (D185): the sparse engine's plain drops for loop h's exit at `point` (canonical c).
    // A plain holder (not in A) dead there is dropped from the index only, its references stay
    // stale (D186, sp6d4) and a stale one is skipped (D404), so the drop is index minus D(h, c)
    // whatever the state: the same as visiting full_plain(h) one by one. D joins `dropped`
    // (ids not indexed leave nothing in the minus).
    void exit_drop(const State& state, uint32_t h, uint32_t c, uint32_t point, uint64_t& walked,
                   IdSet& dropped);
    void prune(State& state, uint32_t point);
    // Scope `level` ends. `symbols` = the locals declared in it (a3 CFG `scopes`, which also
    // lists the call temporaries the statements create): inner scopes closed theirs already, so
    // only these can sit at `level` (O(declared), not O(locals)).
    void close(State& state, int level, const int* symbols, size_t count);
    // CLOSE_CHECK hook for close()'s no-loan shortcut: the full scan by depth. sp6g3: a loan
    // whose root local closed earlier (a sibling scope at the same depth, so not in `symbols`
    // and gone from the state) is an escape already in the state: its store raises E0204 in
    // the same pass (sparse phase 2 visits the then-branch with the fixpoint's back-edge state
    // before the else-branch store that made it), so it is no skipped close (model_s1463 /
    // model_s10685 false alarms).
    void close_check_scan(const State& state, int level, const int* symbols, size_t count);
    // The first active loan whose root storage is declared at `level` or deeper (closing now).
    // sp6f: the H query under the sparse engine (the scan needs no wording, so no replay).
    // sp6g2: C (`outliving_c`, the closing roots' loans); sp6g3b: dovetailed with H, the first
    // done decides; CROSSCHECK: H == C == the answer (E9000 on a difference).
    const Loan* outliving_loan(const State& state, int level, const std::vector<Root>& closing);
    struct FullExprScope {
        std::vector<uint64_t>& stack;
        explicit FullExprScope(BorrowChecker& self) : stack(self.active_full_exprs) {
            stack.push_back(self.next_full_expr++);
        }
        FullExprScope(const FullExprScope&) = delete;
        FullExprScope& operator=(const FullExprScope&) = delete;
        ~FullExprScope() {
            stack.pop_back();
        }
    };
    bool active_temporary_root(const Root& root) const {
        const auto found = temporary_full_expr.find(root);
        if (found == temporary_full_expr.end()) {
            return false;
        }
        return std::find(active_full_exprs.begin(), active_full_exprs.end(), found->second) !=
               active_full_exprs.end();
    }
    void store(State& state, int id, Type type, Value value, int level, Span span,
               bool temp_store = false);
    void store_scan(const LoanSet& checked, int level, Span span, bool temp_store = false);
    // R8.3 (S1, history.md#concurrency section 2): a scoped thread's closure may borrow only the
    // scope body's inputs (what the body closure captured, which outlives the scope's join, or a
    // global); a body local or temporary dies before the join, and any other function's inputs
    // may end before it (only the closure literal `thread::scope` runs is a scope body).
    void scoped_spawn_scan(const LoanSet& checked, Span span, bool spawn_own_scope);
    // A deferred call's captured references must not borrow a temporary (resource / root).
    void defer_scan(const LoanSet& checked, Span span);
    void store_value(State& state, int id, Type type, Value value, int level);
    // A place's paths after one top-level use of it, checked against its root's moved fields.
    // `&*p` / `&(*p).f` / `&(*p)[i]` with `p` a raw pointer place: the pointer `p`, else null.
    static const Expr* raw_deref_pointer(const Expr& operand) {
        const Expr* root = &operand;
        while (root->kind == Expr::Member || root->kind == Expr::Index) {
            root = root->args[0].get();
        }
        return root->kind == Expr::Dereference && root->args[0]->type.pointer() &&
                       root->args[0]->is_place
                   ? root->args[0].get()
                   : nullptr;
    }
    std::vector<Access> places(const Expr& e, State& state, bool overwrite = false) {
        auto result = place_paths(e, state, overwrite);
        if (state.reachable()) {
            for (const auto& place : result) {
                check_moved(place.path, state, overwrite, e.span);
            }
        }
        // D769: a place through rr (`*rr.a = v`) also reads r; after the operand prunes above.
        touch_referents(state, borrow_cfg::chain_root(e));
        return result;
    }
    // D110: a moved field, or anything under it, is gone: E0201 (moved on every incoming path)
    // or E0203 (on some). A use of an aggregate above a moved field names that field (E0206).
    // `overwrite` (`place = value`) reinitialises exactly a moved field or an aggregate above
    // one; writing into a moved field stays E0201 / E0203.
    void check_moved(const Path& path, const State& state, bool overwrite, Span span) const;
    [[noreturn]] void fail_moved(const std::string& code, const std::string& message, Span span,
                                 Span moved) const {
        Diagnostic diagnostic{code, message, span, source.locate(span)};
        diagnostic.related.push_back({source.locate(moved), "field moved here"});
        source.fail(std::move(diagnostic));
    }
    // `a.b` for a field path below a value of `type` (struct fields only).
    std::string field_name(const Type& type, const Projection& path) const;
    std::vector<Access> place_paths(const Expr& e, State& state, bool overwrite = false);
    std::vector<Access> deref_places(const Expr& pointer_expr, const Type& referent_type, Span span,
                                     State& state);
    Value borrow_places(const Expr& point, const Type& referent_type,
                        const std::vector<Access>& paths, bool mut, State& state);
    // Only the base of a consumed subview may hand its loan back to the same
    // local. Moving that local in a bound (or elsewhere in the RHS) still overlaps.
    static bool narrows_local(const Expr& right, int id);

    // `base.slice(start, end)`: the base is computed before start and end, so it must stay
    // unchanged while they run (shared reservation, as for Index). The result loan is taken
    // after the bounds, so `m.slice(1, m.len())` passes.
    Value subslice(const Expr& e, State& state);
    Value match_scrutinee(const Expr& e, State& state) {
        generic_results.match(e);
        return scrutinee_value(*e.args[0], state);
    }
    // A `match` / `if let` scrutinee. A `&mut` variable is reborrowed, not moved, so the
    // payload loans derive from the reborrow and the variable stays usable after the match.
    Value scrutinee_value(const Expr& arg, State& state);
    // Records the scrutinee places of each guarded arm of a `&mut` match (see guard_frozen).
    void freeze_guards(const Expr& e, const Value& scrutinee);
    // An arm's guard runs with a shared loan on the scrutinee places held: reads pass, any
    // mutable use or assignment of them is E0202. The loan ends with the guard.
    void guard_expression(const MatchArm& arm, State& state);
    Value match_payload(const Expr& e, const MatchArm& arm, size_t index, const Value& scrutinee,
                        State& state);
    // A payload binding of a borrowed scrutinee: a loan on `suffix` below each referent (a
    // variant loan: replacing or mutating the scrutinee conflicts while the binding lives).
    Value borrowed_payload(const Expr& arg, const Value& scrutinee, const Projection& suffix,
                           const Type& type, State& state);
    // D110: `move x.f..` out of a local aggregate. Every aggregate on the path must be a struct
    // without a custom destructor (spec l.340). Through a reference or an owned allocation the
    // move stays unsupported (E0901), except the DF.2b move-restore (D759): through `&mut`
    // references only, as the one `move` of the place stored by the same statement.
    // R4-4: hidden bindings of destructuring `let`s (their destructor never runs).
    std::unordered_set<int>& destructured = tables.destructured;
    void move_field(const Expr& e, const Value& moved_value, State& state);
    // DF.2b (D759): `place = .. (move place) ..` with `place` reached through `&mut`. Sound
    // because nothing can observe the moved place before the store restores it: the root
    // occurs in the value only inside this one `move` (no other read, borrow or call sees it),
    // an older loan into the place conflicts with the move's write access, no `match` / `try`
    // leaves the statement early, and a panic aborts without unwinding (spec §7). The field
    // carries no destructor, so the store drops nothing and no cleanup sees the hole.
    void move_restore(const Expr& e, const Expr& root, const Value& moved, State& state);
    // DF.3c slice 3 (K16a, D110 through `&mut`): `let s = (move self.rest).split()` leaves a hole
    // in the caller's referent, kept in the parameter local's moved fields (see moved_owner).
    // Sound because `self` is the only path to the referent while the call runs: every use of
    // the hole or of an aggregate above it is E0201 / E0203 / E0206 (check_moved), a store of
    // the whole field restores it, and every exit (return, `try`, the end) with a hole left is
    // E0206 (check_holes). A panic aborts without unwinding (spec §7), so no caller sees it.
    // Only one `&mut` hop from a parameter, and only a field without cleanup (the store into
    // the hole drops nothing).
    void move_out(const Expr& e, const Expr& root, size_t hops, const Projection& path,
                  const Value& moved, State& state);
    // K16a: a store of a hole (or an aggregate above it) through the parameter fills it.
    // DF.4a: `target` is exactly a field this body certainly moved out of a `&mut` parameter.
    // HX1.3: the place holds no value to drop: a local's field or a `&mut` parameter's hole
    // that is certainly moved out (a maybe-moved place may still hold one: it counts as full).
    static bool moved_out(const State& state, const Path& target);
    bool refills_hole(const State& state, const Path& target) const {
        if (!target.root.is_parameter() || !moved_owner(state, target)) {
            return false;
        }
        const auto& holes = state.local_at(target.root.symbol()).moved_fields;
        const auto found = moved_at(holes, target.fields);
        return found != holes.end() && found->path == target.fields && found->certain;
    }
    void restore_hole(State& state, const Path& target);
    // RF2.d.2 (D1068): a value match's leaving block arm. The checker admits straight-line
    // statements ending in `return` or a `never` call only, so this walks them in place (like
    // `?`'s early exit) and runs the `return` checks of the Return step; the branch then ends.
    void leaving_arm(const Stmt& body, State& branch);
    // K16a: an exit with a field still moved out of a `&mut` parameter's referent.
    void check_holes(const State& state, Span span);
    static bool same_place(const Expr& a, const Expr& b);
    // Counts the uses of `symbol` in `e`; false when `e` may leave the statement early.
    static bool restorable_value(const Expr& e, int symbol, size_t& uses) {
        if (e.kind == Expr::Match || e.kind == Expr::Try || !e.arms.empty()) {
            return false;
        }
        if (e.kind == Expr::Name && e.symbol == symbol) {
            ++uses;
        }
        return std::all_of(e.args.begin(), e.args.end(), [&](const auto& arg) {
            return !arg || restorable_value(*arg, symbol, uses);
        });
    }
    Value expression(const Expr& e, State& state, bool inspect = false);
    // D769: a read through rr (`let rr = &r`) also reads r (borrow_cfg referents, used at each
    // level of a chain rooted at rr): r is a prune candidate wherever rr's chain is.
    void touch_referents(State& state, int root) const {
        if (root < 0) {
            return;
        }
        for (const int symbol : cfg.symbol_referents(static_cast<size_t>(root))) {
            state.touch(symbol);
        }
    }
    // An explicit move changes ownership. Report argument facts for any
    // noncopyable local or direct field passed by value, and only suggest an
    // edit when the caller can safely insert `move` at this site. Keep all
    // checks on the error path without mutating the borrow state.
    void suggest_argument_move(const Expr& e, const State& state, const char* message) const;
    ReviewedFix move_edit(const Expr& e) const {
        return {"Insert explicit 'move'",
                source.path,
                receiver_views->edit_hash(source),
                {{{e.span.start, e.span.start}, "move "}}};
    }
    bool isolated_move(const Expr& e, const Expr& root, size_t start) const;
    // A discard consumes its direct operand. Finishing the last read of a
    // value does not transfer ownership or authorize ending its lifetime.
    void reject_discard(const Expr& e, const Local& local, const char* message) const;
    Value evaluate(const Expr& e, State& state, bool inspect);
    // The static-text root's name (D427): no link name contains a space.
    static constexpr const char* static_text_name = "static text";
    void store_local(State& state, int id, const Type& type, Value value, int level, Span span,
                     const Expr& init) {
        const bool fresh = fresh_task(type, init);
        if (fresh) {
            value.results.clear();
        }
        store(state, id, type, std::move(value), level, span);
        if (fresh && state.reachable()) {
            state.local_mut(id).task_executor = Local::idle;
        }
    }
    // A straight-line statement (the forward graph's Simple step); its Enter step charged it and
    // pruned at its Before point.
    void simple(const Stmt& st, State& state, State::HeldResults outer = {});

    // Runs one forward-graph block from `state`; outs[i] = the state its successor i receives.
    // sp5 crosscheck: after a step with a record point, each live local the block has not written
    // equals its sparse entry phi.
    uint32_t record_point(const borrow_cfg::Step& step) const {
        using borrow_cfg::Step;
        if (step.kind == Step::Enter) {
            return liveness->before(step.stmt);
        }
        if (step.kind == Step::Simple || step.kind == Step::Prune) {
            return liveness->after(step.stmt);
        }
        return borrow_ssa::none;
    }
    // sp6h (replaces the D174 Assign-only `reaches` check): every step's writes, less the
    // symbols it found dead, stay inside its static-defs row (sp6 §7, I6) else E9000.
    void static_defs_check(uint32_t block, size_t index, size_t mark);
    void transfer(const borrow_cfg::Forward& graph, const borrow_cfg::ForwardBlock& block,
                  State state, std::vector<std::optional<State>>& outs);
    // An `if let` body is walked by its statements (the forward graph emits no Enter for the
    // block itself), but a3 keys the then-edge deaths (and a `break`'s loop-exit lists) to
    // Before(body): prune there, after the payload store, or a holder dying on that edge stays.
    void prune_body(State& state, const Stmt& st) {
        charge(1);
        prune(state, liveness->before(st.body.get()));
    }
    void branch_if(const Stmt& st, State state, std::vector<std::optional<State>>& outs);
    void branch_match(const Stmt& st, State state, std::vector<std::optional<State>>& outs);

    // Forward loan dataflow over the body's graph (history.md#r4-foundations R4a a4, D105): a
    // worklist in reverse postorder. A block re-runs only when its entry changed: the join of its
    // predecessors' outputs, accumulated at loop heads, so heads only grow and the iteration
    // ends (facts come from finite sets fixed by the function: loans are memoized per borrow site
    // and place, projections are bounded by type depth). Every other block is recomputed from
    // its predecessors, as the old recursive walk recomputed a loop body from its head.
    void forward(State start);
    // D410: the dense oracle pass of a sparse body under CROSSCHECK. Runs `forward` with the
    // dense engine on an eager copy of the start state, off the meter, and hands back its
    // fixpoint entries; the body's loans / identities are shared (same ids in both passes),
    // its counters, diagnostics and use / move facts are restored. A dense reject -> no
    // oracle (empty): the verdict compare is borrow_diff's (--oracle).
    std::vector<std::optional<State>> oracle_pass(const State& start);
    // D410: at the sparse fixpoint, each block both passes reached has the same live entry
    // locals (at the block's first record point), references compared materialized.
    void oracle_verify(const borrow_cfg::Forward& graph,
                       const std::vector<std::optional<State>>& entry,
                       const std::vector<std::optional<State>>& oracle);

  public:
    // `spent` = units this body already used (a dense replay of a sparse reject, D182): the meter
    // starts there, so the two runs share one budget.
    BorrowChecker(Source& source, Function& function, Program& program, Engine engine,
                  uint64_t spent = 0, const ReceiverViewLookup* receiver_views = nullptr,
                  size_t current_unit = SIZE_MAX, borrow_results::Edges* result_calls = nullptr)
        : source(source), function(function), program(program), receiver_views(receiver_views),
          current_unit(current_unit), generic_results(program, function, result_calls, charge),
          engine(engine), body_engine(engine), spent(spent) {}
    // forward-work `addressed_misses=1`: this dense run is the D188 rerun after an A miss.
    void after_addressed_miss() {
        addressed_misses = 1;
    }
    // D1092: a consuming method runs self's destructor on exit. Only its
    // directly guarded optional fields may remain then (linear_field_check
    // traps if one is still set). Keep these paths live during the body,
    // including at overwrites and cancellation points.
    bool released_by_self_drop(int id, const Local& local) const;
    // `error_exit`: a failing `try` or `return err(..)`, where a live linear value is cleaned up
    // normally (spec 9 Linear); a success exit must have consumed it (E0208).
    void check_results(const State& state, Span span, bool error_exit);
    void run(bool check_cancellation = false);

  private:
    // Test hook (history.md#r4-foundations a3): AGNI_INTERNAL_LIVENESS_WORK=1 prints the liveness
    // work per function on stderr, so a test can show it stays linear in the body.
    static bool liveness_work_report() {
        static const bool on = ReadLivenessReport();
        return on;
    }
    // Test hook (a5): AGNI_INTERNAL_CLOSE_CHECK=1 makes close() verify its no-loan shortcut
    // with the full E0204 scan, prune() its death-list walk with a scan of every holder, and
    // the sparse liveness its own invariants (consistency checks for tests; no verdict changes).
    // Test hook (history.md#borrow-sparse sp5, D410): AGNI_INTERNAL_SPARSE_CROSSCHECK=1 runs the
    // dense oracle pass beside a sparse body and the consistency hooks (static defs, index,
    // permits, region invariants), all off the meter (mismatch -> E9000). Test / A-B hook (sp6i,
    // D422): AGNI_INTERNAL_BORROW_SHARE=0 turns shared head phis off.
    static bool share_disabled() {
        static const bool off = ReadShareDisabled();
        return off;
    }
    static bool sparse_crosscheck() {
        static const bool on =
            ReadCrosscheck();
        return on;
    }
    static bool close_check() {
        static const bool on = ReadCloseCheck();
        return on;
    }
    // Loop forest + intervals + death lists (history.md#borrow-sparse sp3, D155), charged as it
    // builds.
    void compute_liveness();
    void analyse();
};

} // namespace crux::borrow_internal

#endif  // AGNI_SRC_BORROW_ENGINE_H_
