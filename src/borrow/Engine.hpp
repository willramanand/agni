#pragma once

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

#include "borrow/Cfg.hpp"
#include "borrow/FlowState.hpp"
#include "borrow/LoanSet.hpp"
#include "borrow/options/BorrowOptions.hpp"
#include "borrow/PlaceIndex.hpp"
#include "borrow/Places.hpp"
#include "borrow/ReceiverViews.hpp"
#include "borrow/Results.hpp"
#include "borrow/Sparse.hpp"
#include "borrow/Ssa.hpp"
#include "borrow/StaticDefs.hpp"
#include "borrow/Tables.hpp"
#include "borrow/Work.hpp"
#include "DiagnosticRules.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "sema/Linear.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni::BorrowInternal
{

// One engine run borrows its program, function, source and receiver index.
// The table slot owns the per-run scratch state. Its pools outlive the
// handles below and are bound to the calling thread only within run().
[[nodiscard]]
auto OptionalMatchArmPossible(const Expr& e, const MatchArm& arm, const Value& value) -> bool;

class BorrowChecker
{
    BorrowTablesSlot m_TablesSlot;
    BorrowTables& m_Tables = m_TablesSlot.Get();
    Source& m_Source;
    Function& m_Function;
    Program& m_Program;
    const Agni::Borrow::BorrowOptions& m_Policy;
    const ReceiverViewLookup* m_ReceiverViews = nullptr;
    const Expr* m_CurrentCall = nullptr;
    size_t m_CurrentUnit = SIZE_MAX;
    BorrowResults::Body m_GenericResults;
    std::unordered_map<int, Type> m_WidenedTypes;
    // The body's interned tables (sp2), freed with the checker: pools first, so
    // every set below refers into them.
    BorrowPlace::IdPool m_IdTable{Charge};
    LoanPool m_LoanTable{Charge};
    // sp6e2: the sparse engine's loan regions (RefSet handles point into it);
    // empty when dense.
    RefRegions m_RegionTable{Charge};
    std::vector<Loan>& m_Loans = m_Tables.m_Loans;
    // Per-place loan index: loans counted {all, exclusive} per place node. A
    // place conflicts only with a loan that overlaps it, so access() skips the
    // live-loan scan when no loan that could conflict overlaps the place; without
    // this, a call passing n references costs O(n^2).
    BorrowPlace::PlaceIndex m_PlaceIndex{Charge, ReturnedOrigin};
    // `signature`: a reference parameter's own loans (analyse), whose root is not
    // a `&` site.
    void AddLoan(Loan loan, bool signature = false);
    std::map<const Expr*, std::map<std::pair<Path, bool>, int>>& m_Identities = m_Tables.m_Identities;
    // L8 (D649): the places a `&mut` scrutinee designates, per guarded arm. A
    // guard may read them but not write or `&mut`-borrow them: a false guard
    // falls through to later arms that bind payload fields by the variant the
    // scrutinee held when it was dispatched.
    std::unordered_map<const MatchArm*, std::vector<Path>>& m_GuardFrozen = m_Tables.m_GuardFrozen;
    // D410: loans from oracle_loans on were taken by the oracle pass;
    // oracle_indexed marks those the sparse pass has put back in the place index
    // (restored to before the oracle).
    size_t m_OracleLoans = SIZE_MAX;
    std::vector<bool> m_OracleIndexed;
    std::map<const Expr*, size_t>& m_ReturnedOrigins = m_Tables.m_ReturnedOrigins;
    std::unordered_map<Root, int, RootHash>& m_RootScopes = m_Tables.m_RootScopes;
    std::unordered_set<Root, RootHash>& m_TemporaryResources = m_Tables.m_TemporaryResources;
    std::unordered_set<Root, RootHash>& m_TemporaryRoots = m_Tables.m_TemporaryRoots;
    std::unordered_map<Root, uint64_t, RootHash>& m_TemporaryFullExpr = m_Tables.m_TemporaryFullExpr;
    uint64_t m_NextFullExpr = 1;
    std::vector<uint64_t> m_ActiveFullExprs;
    std::unordered_map<Root, size_t, RootHash>& m_ParameterRoots = m_Tables.m_ParameterRoots;
    // R4b b7 (D745): per `&R` parameter symbol, the references its referent
    // carries (`at` = the borrowed field path inside R); each loan is a child of
    // the parameter's own loan.
    std::unordered_map<int, std::vector<Reference>>& m_CarriedParameters = m_Tables.m_CarriedParameters;
    // R4-5 (D1025): each by-value parameter loan (made at entry) -> its parameter
    // index.
    std::unordered_map<int, size_t>& m_ValueLoanParameter = m_Tables.m_ValueLoanParameter;
    // DF.3b slice 5 (D767): the second carried level. Per `&R` parameter symbol,
    // for each reference field of R whose referent carries loans (`f: &F`, F a
    // `ref` parameter), the referent's loans at {parameter, [carried_loans,
    // field.., carried_loans, at..]}, each a child of that field's carried loan.
    // `first` = the reference field's path inside R.
    std::unordered_map<int, std::vector<std::pair<Projection, Reference>>>& m_CarriedNested = m_Tables.m_CarriedNested;
    // R4b b7: per loan of a `&t` borrow of a ref struct local, the references t
    // carried then.
    std::unordered_map<int, std::vector<Reference>>& m_BorrowedCarried = m_Tables.m_BorrowedCarried;
    // DF.3c slice 3 (K16a): per call-result loan, the input loan it was taken
    // below (-1 when more than one), so a store can tell a split of the moved-out
    // view from a reborrow.
    std::unordered_map<int, int>& m_ReturnedInputOf = m_Tables.m_ReturnedInputOf;
    std::set<ReplacementCall>& m_ReplacementEdges = m_Tables.m_ReplacementEdges;
    const Stmt* m_RegisteringDefer = nullptr;
    // R8.3 (S2): one hold site per `Scope.start` call (the Deferred join key),
    // made on first use.
    std::unordered_map<const Expr*, S>& m_SpawnSites = m_Tables.m_SpawnSites;
    // Holders prune() dropped while the right operand of `&&` / `||` / `??` ran
    // (null otherwise). The a3 graph has no block for the operand, so its join
    // (unite of the left state, which still holds them) gets no edge-death row:
    // the logged ids become prune candidates again.
    std::vector<int>* m_PruneLog = nullptr;
    // R4-5 slice 3 (D1031): per fresh arena place dereferenced by the current
    // place walk, the loans its pointer carried (marker stripped). Cleared around
    // each value read / reborrow.
    std::vector<std::pair<Path, std::vector<Reference>>> m_DerefCarried;
    struct DefaultUnionOrigin
    {
        std::string m_CalleeName;
        std::vector<std::string> m_BorrowedParams;
        std::string m_ConflictingParam;
        size_t m_CalleeUnit = SIZE_MAX;
        Span m_CalleeSpan{};
    };
    std::unordered_map<int, DefaultUnionOrigin> m_DefaultUnionLoans;
    struct ReborrowHolders
    {
        std::vector<Access> m_Places;
        size_t m_HeldLimit = 0;
        Span m_Span{};
        const Expr* m_Site = nullptr;
    };
    ReborrowHolders* m_ReborrowHolders = nullptr;
    // test hook counters (forward-work line)
    uint64_t m_ForwardRuns = 0, m_ForwardSteps = 0, m_ForwardScans = 0, m_PruneScans = 0;
    uint64_t m_ExitHits = 0, m_ExitMisses = 0, m_AddressedMisses = 0;
    // sp6d5 exit memo (D185): per (loop h, canonical exit point c, D187) the
    // full_plain(h) symbols dead at c, one interned set. The sparse engine drops
    // a plain holder from the index only (D186), so a loop exit's plain drops are
    // one set minus: a miss walks full_plain(h) once (1 unit per id), a hit costs
    // 1 unit. Belongs to the body's checker (freed with it); one entry per
    // charged miss, so O(source) under the budget.
    std::unordered_map<uint64_t, IdSet>& m_ExitMemo = m_Tables.m_ExitMemo;
    uint64_t m_ExitMemoIds = 0; // ids held by exit_memo (an empty entry counts 1): `tables`
    // sp6f H side (D414): a region's permit union (every reference's permits),
    // valid while the region's generation is unchanged. 1 unit per entry made (+
    // the references unioned), 1 per hit; one entry per region (<= regions,
    // `tables`), freed with the checker.
    std::unordered_map<RefRegions::Handle, PermitEntry>& m_PermitMemo = m_Tables.m_PermitMemo;
    // sp6g C side (sp6 §6): the reverse indexes the candidate-first query walks.
    // A reference's permits are the borrowed place's permits + its own loan
    // (`borrow`), so `loan_children[p]` (every loan taken through a place
    // permitting p) + p are the loans whose references can permit p.
    // `loans_by_root`: loan ids per root (add_loan). `loan_bases`: loan -> the
    // base regions holding a reference to it, indexed from `made_bases()` as they
    // come
    // (`bases_indexed`). All O(source), freed with the checker. Filled only in a
    // sparse body: `loans_by_root` is guarded in add_loan, and the region table
    // (whose `made_bases()` and `Region::ups` the others read) is installed only
    // for the sparse engine (`Symbolic`).
    std::unordered_map<Root, std::vector<int>, RootHash>& m_LoansByRoot = m_Tables.m_LoansByRoot;
    std::unordered_map<int, std::vector<int>>& m_LoanChildren = m_Tables.m_LoanChildren;
    std::unordered_set<uint64_t>& m_ChildEdges = m_Tables.m_ChildEdges;
    std::unordered_map<int, std::vector<RefRegions::Handle>>& m_LoanBases = m_Tables.m_LoanBases;
    size_t m_BasesIndexed = 0;
    // Fault::close (sp6g3 review nit): only the body's first escaping store (by
    // span start) skips its E0204, so the fault never hides a later store's own
    // escape. Keyed on span.start alone: a BorrowChecker checks one function, and
    // a fixpoint revisits the same store at the same span, so one start names one
    // store site.
    std::optional<size_t> m_CloseFaultStore;
    // sp6f2 (sp6 §6): a region's escape summary for the store / match / defer
    // checks: the deepest root scope its loans borrow from and whether any
    // borrows a temporary resource / root. Valid while the region's generation
    // and `scope_version` (bumped when root_scopes or the temporary sets change)
    // are unchanged; same charges + bound as permit_memo.
    std::unordered_map<RefRegions::Handle, EscapeEntry>& m_EscapeMemo = m_Tables.m_EscapeMemo;
    uint64_t m_ScopeVersion = 0;
    // Sparse engine phases (history.md#borrow-sparse sp6 §4, D161 D162): phase 1
    // = the worklist with the Check-tagged checks off (access conflicts, close /
    // store / return / match / defer E0204-E0902 per reference); phase 2 = one
    // RPO pass over the fixpoint entries, checks on. Dense keeps them on
    // throughout. phase2_runs = phase-2 block runs, validations = phase-2 passes
    // whose outs differed from phase 1 (stale snapshot: phase 1 resumes; eager =
    // 0).
    bool m_RegionChecks = true;
    Agni::Borrow::Engine m_Engine; // this run's engine: check_body replays a sparse reject with
                                   // the dense one
    // The engine the body runs under (the D188 A guard): `engine` reads dense
    // while the oracle-first crosscheck runs its dense pass inside a sparse body
    // (D410).
    Agni::Borrow::Engine m_BodyEngine;
    // D410: the dense oracle pass hands its fixpoint block entries out here
    // (eager sets).
    std::vector<std::optional<State>>* m_OracleSink = nullptr;
    uint64_t m_Spent; // units on the meter when run() starts (a replay's sparse run)
    uint64_t m_Phase2Runs = 0, m_Validations = 0;
    BorrowCfg::Graph& m_Cfg = m_Tables.m_Cfg;      // outlives `liveness`, which points into it
    std::optional<BorrowSsa::Liveness> m_Liveness; // built by compute_liveness
    // sp6h static-defs hook (CROSSCHECK): the running forward pass's rows, the
    // write log the hook installs per block transfer and the rows' total.
    const StaticDefs* m_StepDefs = nullptr;
    BorrowSparse::WriteLog m_StaticLog;
    uint64_t m_StaticDefCount = 0;
    uint64_t m_SharedJoins = 0; // sp6i (D422): head joins keyed by an owner head
    uint64_t m_OracleRuns = 0;  // D410 oracle passes run (forward-work line: tests see it ran)
    size_t m_EndLocals = 0;     // most locals still in a state when the body ends or returns
    // SEQ 54: per-statement/join work attribution for E0002 hot-spot notes and W0978 70% budget warnings.
    std::unordered_map<uint64_t, uint64_t> m_StatementWork;
    uint64_t m_LivenessWork = 0;
    void RecordStatementWork(Span span, uint64_t before)
    {
        const uint64_t k_Now = BorrowWork();
        if (k_Now <= before || span.m_End <= span.m_Start)
        {
            return;
        }
        const uint64_t k_Key =
            (static_cast<uint64_t>(static_cast<uint32_t>(span.m_Start)) << 32u) | static_cast<uint32_t>(span.m_End);
        auto& slot = m_StatementWork[k_Key];
        const uint64_t k_Delta = k_Now - before;
        slot = k_Delta > UINT64_MAX - slot ? UINT64_MAX : slot + k_Delta;
    }
    void AttachBudgetNotes(Diagnostic& diag, uint64_t budget) const;
    int m_Scope = 0;
    // FR-646: loop-exit states captured during a `Simple` step for `Step::Kind::LoopExit` edges.
    std::vector<std::pair<const Stmt*, State>> m_PendingLoopExits;
    bool m_CheckingGuard = false;
    bool m_Cancellation = false;
    // Set by `move` for its projected operand: that place evaluation consumes its
    // obligations.
    bool m_ConsumeNext = false;
    // DF.2b (D759): while the value of `place = value` with `place` reached
    // through a reference is evaluated, the place and value; `restore_moved` once
    // its one `move place` ran.
    const Expr* m_RestorePlace = nullptr;
    const Expr* m_RestoreValue = nullptr;
    const std::vector<Access>* m_RestoreTargets = nullptr;
    bool m_RestoreMoved = false;

    // Every result position of `type` below `prefix`; `one_level` stops after one
    // level and summarizes each child (expanding a summary where a projection
    // needs it).
    void ResultPaths(const Type& type, Projection prefix, Facts<Projection>& paths, bool oneLevel = false) const;
    void Descend(const Type& type, Projection prefix, Facts<Projection>& paths, bool oneLevel) const
    {
        if (oneLevel)
        {
            Summarize(type, std::move(prefix), paths);
        }
        else
        {
            ResultPaths(type, std::move(prefix), paths);
        }
    }
    // Types named by summaries, indexed in first-use order (deterministic within
    // a body).
    std::vector<const Type*>& m_SummaryTypes = m_Tables.m_SummaryTypes;
    std::unordered_map<const Type*, size_t>& m_SummaryIndex = m_Tables.m_SummaryIndex;
    void Summarize(const Type& type, Projection prefix, Facts<Projection>& paths) const;
    // The type at `path[from..]` below `type`, or null when the path leaves its
    // value.
    [[nodiscard]]
    auto TypeAt(const Type& type, const Projection& path, size_t from) const -> const Type*;
    // DF.4a: whether obligation position `path` below `type` is (or, a summary,
    // holds) a result (E0301, pending on every exit) rather than only linear
    // values (E0208, success exits).
    [[nodiscard]]
    auto ResultPosition(const Type& type, const Projection& path) const -> bool
    {
        if (Summary(path))
        {
            return m_SummaryTypes[path.back()]->ContainsResult();
        }
        const Type* at = TypeAt(type, path, 0);
        return !at || at->m_Form == Type::Form::Result;
    }
    [[nodiscard]]
    auto AnyResult(const Type& type, const Facts<Projection>& paths) const -> bool
    {
        for (const auto& path : paths)
        {
            if (ResultPosition(type, path))
            {
                return true;
            }
        }
        return false;
    }
    // A latent result imposes a condition on its parameter at a loss site.
    // A linear root is its own position. Its fields have separate paths.
    auto AbandonPath(const Type& type, const Projection& path) -> bool
    {
        const auto* at = Summary(path) ? m_SummaryTypes[path.back()] : TypeAt(type, path, 0);
        if (!at)
        {
            return true;
        }
        if (Summary(path) || at->m_Form == Type::Form::Parameter)
        {
            m_GenericResults.Abandon(*at);
        }
        return at->ContainsLinear();
    }
    auto AbandonPaths(const Type& type, const Facts<Projection>& paths) -> bool
    {
        if (m_Function.m_Generics.empty())
        {
            return !paths.Empty();
        }
        bool linear = false;
        for (const auto& path : paths)
        {
            linear |= AbandonPath(type, path);
        }
        return linear;
    }
    // Is the element represented in the projection tree? A visible field
    // already has precise facts (e.g. a known-empty optional). A raw pointer
    // to an allocation and the contents of Uninit have no such projection.
    [[nodiscard]]
    auto HasElementProjection(const Type& owner, const Type& element) const -> bool;
    // Recover the binding only on failure. The pending paths belong to this
    // local, but its current contents need not be the value from the initializer.
    void BindingOrigin(DiagnosticFacts& facts, int id, const char* subject) const;
    struct CancellationPoint
    {
        const char* m_Description;
        const char* m_Operation;
        bool m_Suspension;
    };
    static constexpr CancellationPoint k_OnAwait{"at `await`", "await", true};
    static constexpr CancellationPoint k_BeforePoll{"before the first poll", "cancel-before-poll", false};
    // A path can name a particular linear root or summarize many possible
    // obligations in an unexamined payload. Visit each summarized type once,
    // even when many fields share it. A cleanup flag on some other field does
    // not give this root a rollback destructor.
    void CheckRollback(const Type& type, const Facts<Projection>& pending, Span span, CancellationPoint point,
                       int id) const;
    // E0208 at an exit or overwrite that would end the linear value(s) pending in
    // `local`.
    void FailLinear(const Local& local, std::string_view what, Span span, int id, std::string operation);
    // Positions below `prefix`, re-rooted there; a summary above it yields the
    // summary of the projected type.
    [[nodiscard]]
    auto ProjectResults(const Facts<Projection>& paths, const Projection& prefix) const -> Facts<Projection>;
    // Expands, one level at a time, every summary whose base lies above `prefix`
    // (or at it, when `inclusive`), so positions at and below `prefix` are listed
    // apart from their siblings.
    void ExpandToward(Facts<Projection>& paths, const Projection& prefix, bool inclusive) const;
    void ReplaceResults(Facts<Projection>& paths, const Projection& prefix, const Facts<Projection>& replacement) const
    {
        ExpandToward(paths, prefix, false);
        Replace(paths, prefix, replacement);
    }
    [[nodiscard]]
    auto Unknown(const Type& type) const -> Value
    {
        auto value = BasicValue(type);
        Summarize(type, {}, value.m_Results);
        // One summary per result-bearing type (D105), not 2^depth positions.
        Charge(FactCount(value) + Words(value.m_Results));
        return value;
    }
    // D1031 / D1034: below a place the current walk reached by dereferencing a
    // pointer that carries its referent's loans (a fresh arena place, an
    // `ArenaList.get` element), those loans relative to `fields`; nullopt when no
    // recorded dereference reached it.
    [[nodiscard]]
    auto RecordedCarried(const Root& root, const Projection& fields) const -> std::optional<std::vector<Reference>>;
    // R4b b7 (D745): the references the ref struct at `path` carries below
    // `extra` (`at` relative to that field): a local's stored value, or a `&R`
    // parameter's carried loans. nullopt = the referent's loans are unknown (a
    // returned origin, a deeper carried level).
    [[nodiscard]]
    auto CarriedReferences(const State& state, const Path& path, const Projection& extra, const Type& type) const
        -> std::optional<std::vector<Reference>>;
    // R4b b7: a `from p.field` call's returned input = the loans that field
    // carries: of a by-value ref struct argument, its references at the field; of
    // a `&R` argument, the referent's carried loans there. DF.2 (D128, D745): a
    // borrow stored through a reference to a ref struct
    // (`self.rest = self.rest.slice(1, n)`) may carry only loans the referent
    // already holds at that field position, so the caller's view of the
    // referent's loans never grows. Any other loan (another input's, a local's, a
    // fresh reborrow of the field itself) is E0204.
    void SameLoanStore(const Expr& place, const std::vector<Access>& targets, const Value& value, const State& state,
                       Span span) const;
    // SA.12 (D-C314, was D775 for `memory::replace` only): a call whose callee
    // may store a `T` into `*dest` (`dest: &mut T`, a signature StorePlan) is the
    // store `*dest = value` at the caller (bodies of the shape move bitwise,
    // unseen by the checker). `*dest` a caller local place: store_into_local.
    // Otherwise the caller keeps its view of what `*dest` carries, so as in
    // same_loan_store (D758) every stored loan must be one `*dest` already holds
    // at the same position (or a split of it, returned_below); a `T from dest`
    // result (the old value) takes those held loans (a carried path, see
    // field_references), so it never outlives what
    // `*dest` borrowed.
    void SameLoanCallStore(const Expr& e, const Reference& target, const Type& referent, const LoanSet& stored,
                           Span span, const State& state) const;
    // SA.12 (D-C314 rule 2): `*dest` is the caller local place `path`: it takes
    // the stored loans beside its own (weak update: the callee may also not
    // store), and its variant facts at and below the place become unknown, as an
    // assignment of an unknown value there would.
    void StoreIntoLocal(const Path& path, const LoanSet& stored, State& state);
    // The callee may select any subplace of its published sources. Each borrowed
    // field therefore retains the whole returned loan. Compute positions at the
    // use type, as a ref enum can hold a reference to a different borrowed
    // record.
    [[nodiscard]]
    auto SharedFields(const Reference& reference, const Type& type) const -> std::vector<Reference>
    {
        std::vector<std::pair<Projection, Type::Form>> paths;
        BorrowPaths(type, {}, paths);
        std::vector<Reference> result;
        result.reserve(paths.size());
        for (auto& path : paths)
        {
            result.push_back({reference.m_Loan, reference.m_Permits, std::move(path.first)});
        }
        return result;
    }
    // SA.12 (D-C314 rule 1): the loans source argument `kind` may deliver as a
    // `T`: by value its own; `&T` / `&mut T` its referent's carried loans (E0902
    // when unknown, as for a `from p.field` result). Other shapes: every loan it
    // carries (refused by the caller).
    [[nodiscard]]
    auto StoreSourceLoans(const Expr& arg, StoreInto::Kind kind, const Value& argument, const State& state) const
        -> LoanSet;
    // R4-5 (D1025): the index of the parameter whose referent `path` names
    // directly (no reference field, owner or call-origin step on the way), if
    // any.
    [[nodiscard]]
    auto DirectParameter(const Path& path) const -> std::optional<size_t>;
    // R4-5 (D1025, the D-C316 callee relaxation for container stores): this
    // function's own signature makes `dest` a `whole` store target of by-value
    // `T` sources, so its callers account for every loan such a source carries
    // (D1023 placement). Storing one of those anywhere into `*dest` needs no
    // check here. Only the parameter's own entry loans count: a reborrow or split
    // of one leaves the source usable here, an alias of what is stored.
    [[nodiscard]]
    auto RelaxedStore(size_t dest, int loan) const -> bool;
    // R4-5 (D1018, D1023-D1025): a `whole` store plan entry (`ArenaList.push`, a
    // container store). A local dest takes the loans at its root (opaque list) or
    // at each of its referent's borrow positions (any field may hold them). A
    // dest that is this function's own parameter takes the loans its signature
    // covers (relaxed_store) and, for the opaque list, loans the list already
    // holds at any position; other loans follow the same-loan store (E0204).
    void WholeStoreCall(const Expr& e, const StoreInto& entry, const Type& referent, const LoanSet& loansIn,
                        const LoanSet& targets, State& state);
    // SA.12 (D-C314 rules 2-3, D-C315): run a call's store plan once its
    // arguments are evaluated. `stored[i]` / `dests[i]` = argument i's source
    // loans / references. Returns the loans stored into the `T from d` result's
    // dest (what `*d` may hold after the call).
    auto StoreCall(const Expr& e, const std::vector<LoanSet>& stored, const std::vector<LoanSet>& dests, State& state)
        -> LoanSet;
    // DF.3c slice 3 (K16a): `loan` was taken by `from` calls directly on `held`
    // itself (each link a call result whose one input loan is the previous link,
    // ending at `held`, e.g.
    // `(move self.rest).split_first_mut().rest` on the moved-out view): a
    // subplace of what the field already holds, so the caller's view of the
    // referent's loans does not grow. Not a fresh-loan origin (an exclusive place
    // of its own), not a call on a reborrow of the field
    // (`self.rest[0..n].split_at_mut(1)`: its input is the reborrow's loan, not
    // `held`).
    [[nodiscard]]
    auto ReturnedBelow(int loan, int held) const -> bool;
    auto FieldReferences(const Expr& e, const Value& sourceValue, const State& state, bool& fieldComplete) const
        -> LoanSet;
    [[nodiscard]]
    auto ProjectValue(const Value& value, const Projection& prefix, const Type& type) const -> Value;
    void BorrowPaths(const Type& type, Projection prefix, std::vector<std::pair<Projection, Type::Form>>& paths) const;
    [[nodiscard]]
    auto ReferenceType(const Type& type, const Projection& path) const -> const Type&;
    void Embed(Value& into, const Projection& prefix, const Value& payload) const;
    // F4 review: an autoref `&mut p` receiver may be two-phase (D1123) when later
    // arguments follow and the call has none of the shapes the reservation does
    // not model. Autoref only (the checker gives it its operand's span): an
    // explicit `f(&mut x, x)` stays one phase.
    static auto AutorefTwoPhase(const Expr& call, const Expr& arg, bool capture) -> bool
    {
        return arg.m_Kind == Expr::Kind::Borrow && arg.m_Autoref && !arg.m_Args.empty() && arg.m_Args[0] &&
               call.m_Args.size() > 1 && !call.m_OperandsFirst && !capture && !call.m_StoreInto &&
               !call.m_ScopedSpawn && arg.m_Type.m_Element && !arg.m_Type.m_Element->ContainsBorrow() &&
               !arg.m_Type.m_Element->ContainsResult();
    }
    // The local a call's returned borrow comes from (`f(&x)`, `x.m()`,
    // `f(x.field)`), when that local carries borrows or is borrowed; null for
    // temporaries, globals, raw pointers.
    static auto BorrowSourceLocal(const Expr& call, size_t index) -> const Expr*;
    // `missing` (F4 review): the kinds of reference with no loan (missing_mut /
    // missing_shared), so a caller sees a possible tag dropped for a lost loan
    // (its branch would go unchecked).
    static constexpr unsigned k_MissingMut = 1, k_MissingShared = 2;
    auto Available(const Type& type, Value& value, Projection prefix = {}, unsigned* missing = nullptr) const -> bool;
    void FilterResults(Value& value) const;
    // R4-14 (D949): a root at one of the further `from a, b` inputs.
    [[nodiscard]]
    auto MoreSourceRoot(const Root& root) const -> bool
    {
        if (!m_Function.m_BorrowSourcesMore)
        {
            return false;
        }
        return std::any_of(m_Function.m_BorrowSourcesMore->begin(), m_Function.m_BorrowSourcesMore->end(),
                           [&](size_t i)
                           {
                               return root == Root::Parameter(m_Function.m_Parameters[i].m_Symbol);
                           });
    }
    void VerifyReturn(const Value& value, Span span);
    // DF.3c slice 4 (K16b / K16d, D124): a `from p.field` result through a
    // reference on an exclusive-kind loan the field carries is a split item at
    // every caller (disjoint per call, see split_origin), so it must be
    // unreachable from `*p` after the return: the carried loan itself (the view
    // moved out) or a call result chained on it, such as
    // `(move self.rest).split_first_mut().first` (see returned_below). A borrow
    // of the field (`&mut self.rest[0]`, a shared `&self.rest[0]` from
    // `&ItemsMut`, or a split of a reborrow) stays reachable: E0204.
    void VerifySplitReturn(const Value& value, const Parameter& parameter, const std::string& name, Span span) const;
    [[nodiscard]]
    auto MatchArmPossible(const Expr& e, const MatchArm& arm, const Value& value, bool hasStructPattern) const -> bool;
    // The local a place's root names, for writing: Locals::at copies the shared
    // trie path.
    static auto LocalAt(State& state, const Path& path) -> Local*
    {
        if (!path.m_Root.IsLocal())
        {
            return nullptr;
        }
        const int k_Id = path.m_Root.Symbol();
        return state.HasLocal(k_Id) ? &state.LocalMut(k_Id) : nullptr;
    }
    // Read-only: a lookup, no copy of shared nodes (reads must not unshare the
    // CoW state).
    static auto LocalFind(const State& state, const Path& path) -> const Local*
    {
        if (!path.m_Root.IsLocal())
        {
            return nullptr;
        }
        return state.Local(path.m_Root.Symbol());
    }
    // DF.3c slice 3 (K16a): the moved fields a place is checked against. A
    // local's own fields; a `&mut` parameter's referent (root parameter) keeps
    // its holes, the fields moved out through it, in the parameter local's list
    // (a reference has no fields of its own, so the reference local itself is
    // never checked against them).
    static auto MovedOwner(const State& state, const Path& path) -> const Local*
    {
        if (!path.m_Root.IsLocal() && !path.m_Root.IsParameter())
        {
            return nullptr;
        }
        const auto* local = state.Local(path.m_Root.Symbol());
        if (!local || path.m_Root.IsLocal() == local->m_Type.Reference())
        {
            return nullptr;
        }
        return local;
    }
    // A copy or move out of `e` takes the obligations below it along. Only locals
    // hold obligations: a referent reached through a reference parameter is the
    // caller's (D148).
    void Consume(const std::vector<Access>& accessed, State& state)
    {
        for (const auto& place : accessed)
        {
            if (LocalFind(state, place.m_Path))
            {
                ReplaceResults(LocalAt(state, place.m_Path)->m_PendingResults, place.m_Path.m_Fields, {});
            }
        }
    }
    // The part of a loan path that names storage of the local: a returned-borrow
    // origin stands for some subplace of what precedes it, so obligations widen
    // to that prefix.
    static auto ObligationPrefix(const Projection& fields) -> Projection
    {
        const auto k_Origin = std::find_if(fields.begin(), fields.end(), ReturnedOrigin);
        return Projection(fields.begin(), k_Origin);
    }
    // `match` through a reference handles the result it designates (D148): the
    // position at the referent leaves the owner's pending set; results nested in
    // its payloads stay there.
    void Discharge(const Value& scrutinee, State& state, Span span);
    // The one local place a borrowed scrutinee designates, when its owner holds
    // obligations.
    [[nodiscard]]
    auto BorrowedReferent(const Expr& e, const Value& scrutinee, const State& state) const -> std::optional<Path>;
    // In an arm of a borrowed match the referent holds the arm's variant:
    // obligations under the other variants' payloads do not exist there (D148). A
    // later write re-adds what it stores.
    void Narrow(const Expr& e, const MatchArm& arm, const Path& path, State& state) const;
    // See docs/architecture/local-task-results.md. A constructor proves only
    // that the private output starts empty. Never erase obligations in the op
    // or in any other field, even if a future Task layout adds more storage.
    [[nodiscard]]
    auto FreshTask(const Type& type, const Expr& init) const -> bool;
    // Only the exact place `&mut local` (including method autoref) is tracked.
    static auto BorrowedLocal(const Expr& arg) -> int
    {
        if (arg.m_Kind == Expr::Kind::Borrow && arg.m_Type.m_Form == Type::Form::MutableReference &&
            arg.m_Args.size() == 1 && arg.m_Args[0]->m_Kind == Expr::Kind::Name && arg.m_Args[0]->m_LinkName.Empty())
        {
            return arg.m_Args[0]->m_Symbol;
        }
        return -1;
    }
    // run() ends all registrations on this executor. The pending result itself
    // stays live until take() transfers it to the caller.
    static void UpdateRegistrations(State& state, int executor, int next)
    {
        Charge(1 + state.Pending().Size());
        for (const int k_Id : state.Pending())
        {
            if (const auto* local = state.Local(k_Id); local && local->m_TaskExecutor == executor)
            {
                state.LocalMut(k_Id).m_TaskExecutor = next;
            }
        }
    }
    // A callee given `&mut` to result-bearing storage may store a new result
    // there (D149): the referent's obligations are pending again and its variant
    // facts are unknown.
    void Reinstate(const Path& path, const Type& referent, State& state);

    static auto LocalRoot(int id) -> Root
    {
        return Root::Local(id);
    }
    // A global's root: its link name interned to an index (one per name and
    // body).
    std::unordered_map<std::string, int>& m_GlobalRoots = m_Tables.m_GlobalRoots;
    std::vector<const std::string*>& m_GlobalNames =
        m_Tables.m_GlobalNames; // index -> link name (keys of global_roots)
    auto GlobalRoot(const std::string& name) -> Root
    {
        Charge(1);
        const auto [k_Found, k_Fresh] = m_GlobalRoots.try_emplace(name, static_cast<int>(m_GlobalRoots.size()));
        if (k_Fresh)
        {
            m_GlobalNames.push_back(&k_Found->first);
        }
        return Root::Global(k_Found->second);
    }
    // D427 / FR-221: static-text (literal views' bytes) and immutable
    // program-lifetime `static` globals outlive every body, so a returned
    // borrow may reference them whatever the `from` input.
    [[nodiscard]]
    auto StaticLifetimeRoot(Root root) const -> bool;
    // Internal-error text: a global root keeps its link name (the pre-interning
    // "global:name").
    [[nodiscard]]
    auto RootName(Root root) const -> std::string
    {
        if (!root.IsLocal() && !root.IsParameter())
        {
            const auto k_Index = static_cast<size_t>(root.Symbol());
            return "global:" +
                   (k_Index < m_GlobalNames.size() ? *m_GlobalNames[k_Index] : "#" + std::to_string(k_Index));
        }
        return (root.IsLocal() ? "local:" : "parameter:") + std::to_string(root.Symbol());
    }
    [[nodiscard]]
    auto WholeParameter(const Path& path, const Type& type) const -> std::optional<size_t>;
    // Loan ids are `int` (a representation bound: one function cannot hold 2^31
    // borrow sites). L1 slice 2: spans of `for` loop view / iterator bindings,
    // for the E0202 note.
    std::vector<Span> m_ForHeads;
    // HX1.2 (D1000): set while close() checks a destructor's use of the loans a
    // value carries, for the E0202 note.
    bool m_DropUseNote = false;
    [[nodiscard]]
    auto NextLoan(Span span) const -> int
    {
        if (m_Loans.size() >= static_cast<size_t>(INT32_MAX))
        {
            FailBorrow(m_Source, "E0002", "a function exceeds 2^31 - 1 loans (32-bit loan ids)", span);
            return 0;
        }
        return static_cast<int>(m_Loans.size());
    }
    // A join keeps a representative move site. Do not claim it ran on every path.
    void PathMove(Span span, Span moved, const std::string& message, bool field, bool overwrite = false) const;
    // E0201 / E0203 on a moved whole local, with a "moved here" note at its move
    // (R3d.5).
    void FailLocalMoved(const Local& local, const std::string& message, Span span) const;
    void RequireReady(const Local& local, Span span);
    // One unit per reference kept (sp3: a value can carry a reference per loan in
    // a chain). D165 (sp6e4): the sparse engine keeps one Held per value carrying
    // its RefSet handle, 1 unit (a chain's retains linear); the references are
    // read where the live loans are.
    void Retain(State& state, const Value& value);
    // The live loans: every permit of a reference held by a local (not
    // `ignore_local`, not moved), a deferred call's argument or the first
    // `held_limit` statement temporaries; `certain` = those held on every path.
    // Holders come from the holder index (state.borrowers()), not a walk of every
    // local; each holder and reference visited is one unit, the unions are the
    // pool's.
    struct Live
    {
        IdSet m_All, m_Certain;
    };
    [[nodiscard]]
    auto Active(const State& state, int ignoreLocal = -1, std::optional<size_t> heldLimit = {}) const -> Live;
    // `site`: the borrow expression this access belongs to (null for a plain
    // access). A loan taken at that same site and still live is the previous loop
    // iteration's: one id covers every iteration's loan there, so a conflict with
    // it has lost alias identity (E0902). sp6f H side (D414): the sparse engine's
    // phase-2 query. Region handles are memoized to their permit union, so a
    // holder costs 1 unit while its region is unchanged (not 1 per reference). No
    // `certain` set: wording is a message, computed by the replay (D165).
    [[nodiscard]]
    auto HSide() const -> bool
    {
        return m_Engine == Agni::Borrow::Engine::Sparse && CurrentRefRegions() != nullptr;
    }
    auto PermitsOf(const RefSet& refs) -> IdSet;
    // D432: a miss folds the region DAG (one entry per region visited, each a
    // charged unit), so a region built on memoized ones costs its own edges, not
    // its references.
    auto PermitFold(RefRegions::Handle region) -> IdSet;
    // D432: the escape summary join (OR / OR / OR / max): a region's = its
    // parts'.
    static void JoinEscape(EscapeSummary& into, const EscapeSummary& from)
    {
        into.m_MaxScope = std::max(into.m_MaxScope, from.m_MaxScope);
        into.m_TempResource = into.m_TempResource || from.m_TempResource;
        into.m_TempRoot = into.m_TempRoot || from.m_TempRoot;
        into.m_Foreign = into.m_Foreign || from.m_Foreign;
    }
    // The escape summary of explicit references (one unit each): the
    // per-reference scan.
    auto EscapeExplicit(const LoanSet& refs) -> EscapeSummary;
    // sp6f2: the frozen region summary (memoized per handle). CROSSCHECK: == the
    // per-reference scan of the materialized set (E9000 on a difference).
    auto EscapeOf(const RefSet& refs) -> EscapeSummary;
    auto ActiveH(const State& state, int ignoreLocal = -1, std::optional<size_t> heldLimit = {}) -> IdSet;
    // sp6g C side (sp6 §6): which candidate loans are live, candidate-first. A
    // reference's permits are its own loan + the permits of the references it was
    // taken through (`borrow`, `Access::parents`), so the references that can
    // permit loan L hold L or a descendant of L in the direct-parent child graph
    // (`loan_children`, BFS closure). From the base regions holding those loans
    // the walk goes up the `ups` edges to a holder's region (live borrowers but
    // ignore_local / moved, deferred arguments, held values under the limit) and
    // checks it exactly (a reference permitting L). A value-less held entry is
    // checked directly. sp6g2: charged (1 per candidate, loan of the closure,
    // region visited; materialize its own). sp6g2b: a region's holders come from
    // the region -> holders index (`Region::holders`, `note_holder` at each write
    // giving a holder a region), checked against the state, so a query no longer
    // scans every borrower / deferred argument / held value.
    struct CHolders
    {
        int m_IgnoreLocal = -1;
        size_t m_HeldCount = 0;
    };
    auto MakeCHolders(const State& state, int ignoreLocal, std::optional<size_t> heldLimit) -> CHolders
    {
        const SiteScope k_SiteScope(Site::Region);
        CHolders holders{ignoreLocal, std::min(state.Held().size(), heldLimit.value_or(state.Held().size()))};
        if (SparseCrosscheck())
        {
            const MeterPause k_Pause;
            CheckHolderIndex(state, holders);
        }
        return holders;
    }
    // Whether a live holder holds `at` now: a listed local still indexed
    // (borrowers), not ignored / moved, with this handle; else a deferred
    // argument or a held value under the limit with it (that list scanned only
    // for a region listed under its key, and only after the locals: a retained
    // value is listed before the local it is stored into). 1 unit per listed
    // holder, + the list scanned.
    auto HeldNow(RefRegions::Handle at, const State& state, const CHolders& holders) -> bool;
    // CROSSCHECK (off the meter): the index lists every live holder under its
    // current region.
    void CheckHolderIndex(const State& state, const CHolders& holders) const;
    void IndexBases(const RefRegions& table);
    // The candidates of one query that are live, in one joint walk (each loan of
    // the candidates' closure and each region visited once per query, not once
    // per candidate): a candidate is live iff a holder's reference permits it,
    // and that reference's loan is in the candidate's closure, its region
    // reachable up from the loan's base region.
    auto LiveC(const std::vector<int>& candidates, const State& state, const CHolders& holders, const RefRegions& table)
        -> IdSet;
    // The live loans that conflict with `place`: candidates = loans on the
    // place's root that conflict and are not permitted.
    auto ActiveC(const Access& place, bool write, const State& state) -> IdSet;
    // sp6g2 close C (`outliving_loan`): candidates = the loans on the closing
    // roots (`close`'s scope list, roots whose storage is declared at `level` or
    // deeper); the lowest live one.
    auto OutlivingC(const State& state, int level, const std::vector<Root>& roots) -> const Loan*;
    // sp6g2: a direct parent of the loans taken through `place`; sparse bodies
    // only (the set is interned and charged, so the dense oracle pays nothing).
    void AddParent(Access& place, int loan)
    {
        if (m_BodyEngine == Agni::Borrow::Engine::Sparse)
        {
            place.m_Parents.Insert(loan);
        }
    }
    // Whether loan `id` conflicts with an access to `place` (the overlap and
    // handle-read rules).
    [[nodiscard]]
    auto Conflicting(const Access& place, bool write, int id) const -> bool;
    void CheckAccess(const Access& place, bool write, const State& state, Span span, const Expr* site = nullptr,
                     const Expr* destination = nullptr);
    // HX1.2 (D1000): a use of a borrow-carrying value that may reach through the
    // loans it carries accesses each loan's place (below carried_use_origin):
    // `write` for an exclusive loan when the use may write through it. The
    // value's own loans (several at one place: a shared and an exclusive result
    // loan of one call) and their ancestors are permitted.
    template <class References>
    void CarriedAccess(const References& carried, bool write, const State& state, Span span)
    {
        const bool k_Certain = [&]
        {
            if constexpr (requires { carried.Size(); })
            {
                return carried.Size() == 1;
            }
            else
            {
                return carried.size() == 1;
            }
        }();
        IdSet own;
        for (const auto& reference : carried)
        {
            own.Merge(reference.m_Permits);
        }
        for (const auto& reference : carried)
        {
            const auto& loan = m_Loans.at(static_cast<size_t>(reference.m_Loan));
            Access place{ReferentPath(loan, reference.m_Loan), own, ReferentMut(loan), k_Certain};
            place.m_Path.m_Fields.push_back(k_CarriedUseOrigin);
            AddParent(place, reference.m_Loan);
            CheckAccess(place, write && ReferentMut(loan), state, span);
            if (BorrowAborted())
            {
                return;
            }
        }
    }
    // HX1.2 (D1000): the destructor gets the value by `&mut`, so dropping it is
    // an exclusive use of the loans it carries: a reborrow through a field that
    // is still live (`p = &mut *t.f` used after the drop) conflicts. The drop
    // happens where a scope ends (close) and where a whole local holding the
    // value is overwritten (`g = G{..}`). `span` is the access site; none = the
    // first carried loan's span (a scope end has no statement span).
    void DropAccess(const Local& local, const State& state, std::optional<Span> span)
    {
        if (local.m_Status == Local::Status::Moved || !local.m_Type.DropReadsLoans())
        {
            return;
        }
        DropCarried(local.m_Value.m_References.Def(), state, span);
    }
    void DropCarried(const LoanSet& carried, const State& state, std::optional<Span> span);
    void LostResult(Span span, const char* operation) const
    {
        FailBorrowRule(m_Source, DiagnosticRules::k_ResultOwner, span, k_UnidentifiedReferent, operation,
                       "Handle each result before joining the branches.", {},
                       {{"expression", span, "the checker cannot identify one result owner here"}});
    }
    void LostCarried(Span span, const char* message, const char* operation,
                     std::optional<Span> loan = std::nullopt) const
    {
        FailBorrowRule(m_Source, DiagnosticRules::k_CarriedOrigin, span, message, operation,
                       "Bind the borrowed value to a local before using it.", {},
                       {{loan ? "loan" : "expression", loan.value_or(span),
                         loan ? "reference taken here" : "the inner loans are unknown here"}});
    }
    auto DiagnosticPlace(const Expr* named, Span span) const -> std::string;
    void LostLoopOrigin(Span span, Span loan, bool returned, const Expr* site = nullptr) const;
    void AccessExplicit(const Access& place, bool write, const State& state, Span span, const Expr* site,
                        const Expr* destination);
    // Only on the error path. Match the loan created for the receiver itself, not
    // a loan carried into another argument, a reservation, or a synthetic
    // scoped-task hold.
    [[nodiscard]]
    auto DeferredReceiver(const State& state, int id, const Loan& loan) const -> const Expr*;
    // Only the actual receiver's access can be attributed to the imported
    // contract. A nested expression inside an argument may fail for an unrelated
    // reason.
    void ReceiverContract(Diagnostic& diagnostic, DiagnosticFacts& facts, const Expr* site) const;
    // D109: every may-conflict is E0202 (a borrow error, not "unsupported"); the
    // message says whether the loan is live on every path to the access (certain)
    // or on some path only (a loan merged at a join, or a place reached through a
    // reference with several targets). The note points at the loan. E0902 stays
    // for lost alias identity: a conflict with the site's own loop-carried loan
    // (access `site`) and the provenance sites.
    void Conflict(const State& state, int id, bool certain, bool write, Span span, const Expr* site,
                  const Expr* destination);
    // R5c.1 slice 3 (X2): a loan taken by `xs.iter()` / `xs.iter_mut()` (the
    // receiver's span, or the call's) names the live iterator and the way out.
    [[nodiscard]]
    auto IteratorNote(Span span) const -> std::optional<std::string>;
    // `check` = false takes the loan without the conflict query: a guard's freeze
    // loan (D649) is made after the arm's payload bindings, whose loans it must
    // not conflict with.
    auto Borrow(const Expr& point, const Access& place, bool mut, State& state, bool check = true) -> Reference;
    // sp6g3b CROSSCHECK hook I7 (off the meter): a new reference's permits are
    // its own loan + its parents' permits, so each permitted loan is the
    // reference's loan or an ancestor of it in the child-loan graph: the form C
    // relies on (a reference permitting L holds L or a BFS descendant of L). A
    // permit with no path down to the new loan = E9000.
    void CheckPermitsClosure(const Reference& reference);
    // Clears the references of every holder not live at record `point` and drops
    // it from the set (history.md#borrow-sparse sp3, D155). A holder dies at its
    // last read, on a branch edge, or is never live after it got references: the
    // candidates are the point's death list (edges) and state.touched() (reads
    // and stores since the last prune), one unit each, so the live holders are
    // not scanned again. A node with no record point (none) keeps the old rule:
    // every holder is dead there.
    // sp6d5 (D185): the sparse engine's plain drops for loop h's exit at `point`
    // (canonical c). A plain holder (not in A) dead there is dropped from the
    // index only, its references stay stale (D186, sp6d4) and a stale one is
    // skipped (D404), so the drop is index minus D(h, c) whatever the state: the
    // same as visiting full_plain(h) one by one. D joins `dropped` (ids not
    // indexed leave nothing in the minus).
    void ExitDrop(const State& state, uint32_t h, uint32_t c, uint32_t point, uint64_t& walked, IdSet& dropped);
    void Prune(State& state, uint32_t point);
    // Scope `level` ends. `symbols` = the locals declared in it (a3 CFG `scopes`,
    // which also lists the call temporaries the statements create): inner scopes
    // closed theirs already, so only these can sit at `level` (O(declared), not
    // O(locals)).
    void Close(State& state, int level, const int* symbols, size_t count);
    // CLOSE_CHECK hook for close()'s no-loan shortcut: the full scan by depth.
    // sp6g3: a loan whose root local closed earlier (a sibling scope at the same
    // depth, so not in `symbols` and gone from the state) is an escape already in
    // the state: its store raises E0204 in the same pass (sparse phase 2 visits
    // the then-branch with the fixpoint's back-edge state before the else-branch
    // store that made it), so it is no skipped close (model_s1463 / model_s10685
    // false alarms).
    void CloseCheckScan(const State& state, int level, const int* symbols, size_t count);
    // The first active loan whose root storage is declared at `level` or deeper
    // (closing now). sp6f: the H query under the sparse engine (the scan needs no
    // wording, so no replay). sp6g2: C (`outliving_c`, the closing roots' loans);
    // sp6g3b: dovetailed with H, the first done decides; CROSSCHECK: H == C ==
    // the answer (E9000 on a difference).
    auto OutlivingLoan(const State& state, int level, const std::vector<Root>& closing) -> const Loan*;
    struct FullExprScope
    {
        std::vector<uint64_t>& m_Stack;
        explicit FullExprScope(BorrowChecker& self) : m_Stack(self.m_ActiveFullExprs)
        {
            m_Stack.push_back(self.m_NextFullExpr++);
        }
        FullExprScope(const FullExprScope&) = delete;
        auto operator=(const FullExprScope&) -> FullExprScope& = delete;
        ~FullExprScope()
        {
            m_Stack.pop_back();
        }
    };
    [[nodiscard]]
    auto ActiveTemporaryRoot(const Root& root) const -> bool
    {
        const auto k_Found = m_TemporaryFullExpr.find(root);
        if (k_Found == m_TemporaryFullExpr.end())
        {
            return false;
        }
        return std::find(m_ActiveFullExprs.begin(), m_ActiveFullExprs.end(), k_Found->second) !=
               m_ActiveFullExprs.end();
    }
    void Store(State& state, int id, Type type, Value value, int level, Span span, bool tempStore = false);
    void StoreScan(const LoanSet& checked, int level, Span span, bool tempStore = false);
    // R8.3 (S1, history.md#concurrency section 2): a scoped thread's closure may
    // borrow only the scope body's inputs (what the body closure captured, which
    // outlives the scope's join, or a global); a body local or temporary dies
    // before the join, and any other function's inputs may end before it (only
    // the closure literal `thread::scope` runs is a scope body).
    void ScopedSpawnScan(const LoanSet& checked, Span span, bool spawnOwnScope);
    // A deferred call's captured references must not borrow a temporary (resource
    // / root).
    void DeferScan(const LoanSet& checked, Span span);
    void StoreValue(State& state, int id, Type type, Value value, int level);
    // A place's paths after one top-level use of it, checked against its root's
    // moved fields.
    // `&*p` / `&(*p).f` / `&(*p)[i]` with `p` a raw pointer place: the pointer
    // `p`, else null.
    static auto RawDerefPointer(const Expr& operand) -> const Expr*
    {
        const Expr* root = &operand;
        while (root->m_Kind == Expr::Kind::Member || root->m_Kind == Expr::Kind::Index)
        {
            root = root->m_Args[0].Get();
        }
        return root->m_Kind == Expr::Kind::Dereference && root->m_Args[0]->m_Type.Pointer() &&
                       root->m_Args[0]->m_IsPlace
                   ? root->m_Args[0].Get()
                   : nullptr;
    }
    auto Places(const Expr& e, State& state, bool overwrite = false) -> std::vector<Access>
    {
        auto result = PlacePaths(e, state, overwrite);
        if (BorrowAborted())
        {
            return {};
        }
        if (state.Reachable())
        {
            for (const auto& place : result)
            {
                CheckMoved(place.m_Path, state, overwrite, e.m_Span);
                if (BorrowAborted())
                {
                    return {};
                }
            }
        }
        // D769: a place through rr (`*rr.a = v`) also reads r; after the operand
        // prunes above.
        TouchReferents(state, BorrowCfg::ChainRoot(e));
        return result;
    }
    // D110: a moved field, or anything under it, is gone: E0201 (moved on every
    // incoming path) or E0203 (on some). A use of an aggregate above a moved
    // field names that field (E0206). `overwrite` (`place = value`) reinitialises
    // exactly a moved field or an aggregate above one; writing into a moved field
    // stays E0201 / E0203.
    void CheckMoved(const Path& path, const State& state, bool overwrite, Span span) const;
    void FailMoved(const std::string& code, const std::string& message, Span span, Span moved) const
    {
        Diagnostic diagnostic{code, message, span, m_Source.Locate(span)};
        diagnostic.m_Related.push_back({m_Source.Locate(moved), "field moved here"});
        FailBorrow(m_Source, std::move(diagnostic));
    }
    // `a.b` for a field path below a value of `type` (struct fields only).
    [[nodiscard]]
    auto FieldName(const Type& type, const Projection& path) const -> std::string;
    auto PlacePaths(const Expr& e, State& state, bool overwrite = false) -> std::vector<Access>;
    auto DerefPlaces(const Expr& pointerExpr, const Type& referentType, Span span, State& state) -> std::vector<Access>;
    auto BorrowPlaces(const Expr& point, const Type& referentType, const std::vector<Access>& paths, bool mut,
                      State& state) -> Value;
    // Only the base of a consumed subview may hand its loan back to the same
    // local. Moving that local in a bound (or elsewhere in the RHS) still
    // overlaps.
    static auto NarrowsLocal(const Expr& right, int id) -> bool;

    // `base.slice(start, end)`: the base is computed before start and end, so it
    // must stay unchanged while they run (shared reservation, as for Index). The
    // result loan is taken after the bounds, so `m.slice(1, m.len())` passes.
    auto Subslice(const Expr& e, State& state) -> Value;
    auto MatchScrutinee(const Expr& e, State& state) -> Value
    {
        m_GenericResults.Match(e);
        if (BorrowAborted())
        {
            return {};
        }
        return ScrutineeValue(*e.m_Args[0], state);
    }
    // A `match` / `if let` scrutinee. A `&mut` variable is reborrowed, not moved,
    // so the payload loans derive from the reborrow and the variable stays usable
    // after the match.
    auto ScrutineeValue(const Expr& arg, State& state) -> Value;
    // Records the scrutinee places of each guarded arm of a `&mut` match (see
    // guard_frozen).
    void FreezeGuards(const Expr& e, const Value& scrutinee);
    // An arm's guard runs with a shared loan on the scrutinee places held: reads
    // pass, any mutable use or assignment of them is E0202. The loan ends with
    // the guard.
    void GuardExpression(const MatchArm& arm, State& state);
    auto MatchPayload(const Expr& e, const MatchArm& arm, size_t index, const Value& scrutinee, State& state) -> Value;
    // A payload binding of a borrowed scrutinee: a loan on `suffix` below each
    // referent (a variant loan: replacing or mutating the scrutinee conflicts
    // while the binding lives).
    auto BorrowedPayload(const Expr& arg, const Value& scrutinee, const Projection& suffix, const Type& type,
                         State& state) -> Value;
    // D110: `move x.f..` out of a local aggregate. Every aggregate on the path
    // must be a struct without a custom destructor (spec l.340). Through a
    // reference or an owned allocation the move stays unsupported (E0901), except
    // the DF.2b move-restore (D759): through `&mut` references only, as the one
    // `move` of the place stored by the same statement. R4-4: hidden bindings of
    // destructuring `let`s (their destructor never runs).
    std::unordered_set<int>& m_Destructured = m_Tables.m_Destructured;
    void MoveField(const Expr& e, const Value& movedValue, State& state);
    // DF.2b (D759): `place = .. (move place) ..` with `place` reached through
    // `&mut`. Sound because nothing can observe the moved place before the store
    // restores it: the root occurs in the value only inside this one `move` (no
    // other read, borrow or call sees it), an older loan into the place conflicts
    // with the move's write access, no `match` / `try` leaves the statement
    // early, and a panic aborts without unwinding (spec §7). The field carries no
    // destructor, so the store drops nothing and no cleanup sees the hole.
    void MoveRestore(const Expr& e, const Expr& root, const Value& moved, State& state);
    // DF.3c slice 3 (K16a, D110 through `&mut`): `let s = (move
    // self.rest).split()` leaves a hole in the caller's referent, kept in the
    // parameter local's moved fields (see moved_owner). Sound because `self` is
    // the only path to the referent while the call runs: every use of the hole or
    // of an aggregate above it is E0201 / E0203 / E0206 (check_moved), a store of
    // the whole field restores it, and every exit (return, `try`, the end) with a
    // hole left is E0206 (check_holes). A panic aborts without unwinding (spec
    // §7), so no caller sees it. Only one `&mut` hop from a parameter, and only a
    // field without cleanup (the store into the hole drops nothing).
    void MoveOut(const Expr& e, const Expr& root, size_t hops, const Projection& path, const Value& moved,
                 State& state);
    // K16a: a store of a hole (or an aggregate above it) through the parameter
    // fills it. DF.4a: `target` is exactly a field this body certainly moved out
    // of a `&mut` parameter. HX1.3: the place holds no value to drop: a local's
    // field or a `&mut` parameter's hole that is certainly moved out (a
    // maybe-moved place may still hold one: it counts as full).
    static auto MovedOut(const State& state, const Path& target) -> bool;
    [[nodiscard]]
    auto RefillsHole(const State& state, const Path& target) const -> bool
    {
        if (!target.m_Root.IsParameter() || !MovedOwner(state, target))
        {
            return false;
        }
        const auto& holes = state.LocalAt(target.m_Root.Symbol()).m_MovedFields;
        const auto k_Found = MovedAt(holes, target.m_Fields);
        return k_Found != holes.end() && k_Found->m_Path == target.m_Fields && k_Found->m_Certain;
    }
    void RestoreHole(State& state, const Path& target);
    // RF2.d.2 (D1068): a value match's leaving block arm. The checker admits
    // straight-line statements ending in `return` or a `never` call only, so this
    // walks them in place (like
    // `?`'s early exit) and runs the `return` checks of the Return step; the
    // branch then ends.
    void LeavingArm(const Stmt& body, State& branch);
    // K16a: an exit with a field still moved out of a `&mut` parameter's
    // referent.
    void CheckHoles(const State& state, Span span);
    static auto SamePlace(const Expr& a, const Expr& b) -> bool;
    // Counts the uses of `symbol` in `e`; false when `e` may leave the statement
    // early.
    static auto RestorableValue(const Expr& e, int symbol, size_t& uses) -> bool
    {
        if (e.m_Kind == Expr::Kind::Match || e.m_Kind == Expr::Kind::Try || !e.m_Arms.empty())
        {
            return false;
        }
        if (e.m_Kind == Expr::Kind::Name && e.m_Symbol == symbol)
        {
            ++uses;
        }
        return std::all_of(e.m_Args.begin(), e.m_Args.end(),
                           [&](const auto& arg)
                           {
                               return !arg || RestorableValue(*arg, symbol, uses);
                           }) &&
               (!e.m_UpdateBase || RestorableValue(*e.m_UpdateBase, symbol, uses));
    }
    auto Expression(const Expr& e, State& state, bool inspect = false) -> Value;
    // D769: a read through rr (`let rr = &r`) also reads r (borrow_cfg referents,
    // used at each level of a chain rooted at rr): r is a prune candidate
    // wherever rr's chain is.
    void TouchReferents(State& state, int root) const
    {
        if (root < 0)
        {
            return;
        }
        for (const int k_Symbol : m_Cfg.SymbolReferents(static_cast<size_t>(root)))
        {
            state.Touch(k_Symbol);
        }
    }
    // An explicit move changes ownership. Report argument facts for any
    // noncopyable local or direct field passed by value, and only suggest an
    // edit when the caller can safely insert `move` at this site. Keep all
    // checks on the error path without mutating the borrow state.
    void SuggestArgumentMove(const Expr& e, const State& state, const char* message) const;
    [[nodiscard]]
    auto MoveEdit(const Expr& e) const -> ReviewedFix
    {
        return {"Insert explicit 'move'",
                m_Source.m_Path,
                m_ReceiverViews->EditHash(m_Source),
                {{{e.m_Span.m_Start, e.m_Span.m_Start}, "move "}}};
    }
    [[nodiscard]]
    auto IsolatedMove(const Expr& e, const Expr& root, size_t start) const -> bool;
    // A discard consumes its direct operand. Finishing the last read of a
    // value does not transfer ownership or authorize ending its lifetime.
    void RejectDiscard(const Expr& e, const Local& local, const char* message) const;
    auto Evaluate(const Expr& e, State& state, bool inspect) -> Value;
    auto EvaluateBorrow(const Expr& e, State& state) -> Value;
    auto EvaluateMove(const Expr& e, State& state) -> Value;
    auto EvaluatePlace(const Expr& e, State& state, bool inspect) -> Value;
    auto EvaluateCall(const Expr& e, State& state) -> Value;
    auto EvaluateCastAndIntrinsics(const Expr& e, State& state) -> Value;
    // The static-text root's name (D427): no link name contains a space.
    static constexpr const char* k_StaticTextName = "static text";
    void StoreLocal(State& state, int id, const Type& type, Value value, int level, Span span, const Expr& init)
    {
        const bool k_Fresh = FreshTask(type, init);
        if (k_Fresh)
        {
            value.m_Results.Clear();
        }
        Store(state, id, type, std::move(value), level, span);
        if (BorrowAborted())
        {
            return;
        }
        if (k_Fresh && state.Reachable())
        {
            state.LocalMut(id).m_TaskExecutor = Local::k_Idle;
        }
    }
    // A straight-line statement (the forward graph's Simple step); its Enter step
    // charged it and pruned at its Before point.
    void Simple(const Stmt& st, State& state, State::HeldResultsState outer = {});

    // Runs one forward-graph block from `state`; outs[i] = the state its
    // successor i receives. sp5 crosscheck: after a step with a record point,
    // each live local the block has not written equals its sparse entry phi.
    [[nodiscard]]
    auto RecordPoint(const BorrowCfg::Step& step) const -> uint32_t
    {
        using BorrowCfg::Step;
        if (!m_Liveness.has_value())
        {
            return BorrowSsa::k_None;
        }
        if (step.m_Kind == Step::Kind::Enter)
        {
            return m_Liveness->Before(step.m_Stmt);
        }
        if (step.m_Kind == Step::Kind::Simple || step.m_Kind == Step::Kind::Prune)
        {
            return m_Liveness->After(step.m_Stmt);
        }
        return BorrowSsa::k_None;
    }
    // sp6h (replaces the D174 Assign-only `reaches` check): every step's writes,
    // less the symbols it found dead, stay inside its static-defs row (sp6 §7,
    // I6) else E9000.
    void StaticDefsCheck(uint32_t block, size_t index, size_t mark);
    void Transfer(const BorrowCfg::Forward& graph, const BorrowCfg::ForwardBlock& block, State state,
                  std::vector<std::optional<State>>& outs);
    // An `if let` body is walked by its statements (the forward graph emits no
    // Enter for the block itself), but a3 keys the then-edge deaths (and a
    // `break`'s loop-exit lists) to Before(body): prune there, after the payload
    // store, or a holder dying on that edge stays.
    void PruneBody(State& state, const Stmt& st)
    {
        Charge(1);
        if (!m_Liveness.has_value())
        {
            return;
        }
        Prune(state, m_Liveness->Before(st.m_Body.Get()));
    }
    void BranchIf(const Stmt& st, State state, std::vector<std::optional<State>>& outs);
    void BranchMatch(const Stmt& st, State state, std::vector<std::optional<State>>& outs,
                     bool hasScrutineeExit = false);

    // Forward loan dataflow over the body's graph (history.md#r4-foundations R4a
    // a4, D105): a worklist in reverse postorder. A block re-runs only when its
    // entry changed: the join of its predecessors' outputs, accumulated at loop
    // heads, so heads only grow and the iteration ends (facts come from finite
    // sets fixed by the function: loans are memoized per borrow site and place,
    // projections are bounded by type depth). Every other block is recomputed
    // from its predecessors, as the old recursive walk recomputed a loop body
    // from its head.
    void Forward(State start);
    // D410: the dense oracle pass of a sparse body under CROSSCHECK. Runs
    // `forward` with the dense engine on an eager copy of the start state, off
    // the meter, and hands back its fixpoint entries; the body's loans /
    // identities are shared (same ids in both passes), its counters, diagnostics
    // and use / move facts are restored. A dense reject -> no oracle (empty): the
    // verdict compare is borrow_diff's (--oracle).
    auto OraclePass(const State& start) -> std::vector<std::optional<State>>;
    // D410: at the sparse fixpoint, each block both passes reached has the same
    // live entry locals (at the block's first record point), references compared
    // materialized.
    void OracleVerify(const BorrowCfg::Forward& graph, const std::vector<std::optional<State>>& entry,
                      const std::vector<std::optional<State>>& oracle);

public:
    // `spent` = units this body already used (a dense replay of a sparse reject,
    // D182): the meter starts there, so the two runs share one budget.
    BorrowChecker(Source& source, Function& function, Program& program, const Agni::Borrow::BorrowOptions& settings,
                  Agni::Borrow::Engine engine, uint64_t spent = 0, const ReceiverViewLookup* receiverViews = nullptr,
                  size_t currentUnit = SIZE_MAX, BorrowResults::Edges* resultCalls = nullptr)
        : m_Source(source), m_Function(function), m_Program(program), m_Policy(settings),
          m_ReceiverViews(receiverViews), m_CurrentUnit(currentUnit),
          m_GenericResults(program, function, resultCalls, Charge), m_Engine(engine), m_BodyEngine(engine),
          m_Spent(spent)
    {
    }
    // forward-work `addressed_misses=1`: this dense run is the D188 rerun after
    // an A miss.
    void AfterAddressedMiss()
    {
        m_AddressedMisses = 1;
    }
    // D1092: a consuming method runs self's destructor on exit. Only its
    // directly guarded optional fields may remain then (CheckLinearFields
    // traps if one is still set). Keep these paths live during the body,
    // including at overwrites and cancellation points.
    [[nodiscard]]
    auto ReleasedBySelfDrop(int id, const Local& local) const -> bool;
    // `error_exit`: a failing `try` or `return err(..)`, where a live linear
    // value is cleaned up normally (spec 9 Linear); a success exit must have
    // consumed it (E0208).
    void CheckResults(const State& state, Span span, bool errorExit);
    void Run(bool checkCancellation, uint64_t* runCounter);

private:
    // Test hook (history.md#r4-foundations a3): AGNI_INTERNAL_LIVENESS_WORK=1
    // prints the liveness work per function on stderr, so a test can show it
    // stays linear in the body.
    [[nodiscard]]
    auto LivenessWorkReport() const -> bool
    {
        return m_Policy.m_LivenessReport;
    }
    // Test hook (a5): AGNI_INTERNAL_CLOSE_CHECK=1 makes close() verify its
    // no-loan shortcut with the full E0204 scan, prune() its death-list walk with
    // a scan of every holder, and the sparse liveness its own invariants
    // (consistency checks for tests; no verdict changes). Test hook
    // (history.md#borrow-sparse sp5, D410): AGNI_INTERNAL_SPARSE_CROSSCHECK=1
    // runs the dense oracle pass beside a sparse body and the consistency hooks
    // (static defs, index, permits, region invariants), all off the meter
    // (mismatch -> E9000). Test / A-B hook (sp6i, D422):
    // AGNI_INTERNAL_BORROW_SHARE=0 turns shared head phis off.
    [[nodiscard]]
    auto ShareDisabled() const -> bool
    {
        return m_Policy.m_ShareDisabled;
    }
    [[nodiscard]]
    auto SparseCrosscheck() const -> bool
    {
        return m_Policy.m_Crosscheck;
    }
    [[nodiscard]]
    auto CloseCheck() const -> bool
    {
        return m_Policy.m_CloseCheck;
    }
    // Loop forest + intervals + death lists (history.md#borrow-sparse sp3, D155),
    // charged as it builds.
    void ComputeLiveness();
    void Analyse();
};

} // namespace Agni::BorrowInternal
