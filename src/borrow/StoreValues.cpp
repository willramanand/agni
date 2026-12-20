#include <cstddef>
#include <utility>

#include "borrow/Engine.hpp"
#include "borrow/FlowState.hpp"
#include "borrow/LoanSet.hpp"
#include "borrow/options/BorrowOptions.hpp"
#include "borrow/Places.hpp"
#include "borrow/Work.hpp"
#include "diagnostic_rules.hpp"
#include "model/Type.hpp"
#include "source/Span.hpp"

namespace Agni::BorrowInternal
{

void BorrowChecker::Store(State& state, int id, Type type, Value value, int level, Span span, bool tempStore)
{
    const SiteScope k_SiteScope(Site::Version);
    if (BorrowAborted() || !state.Reachable())
    {
        return;
    }
    if (HSide())
    {
        // sp6f2: the region's escape summary decides; a hit replays the
        // per-reference scan, which raises the exact diagnostic (first reference,
        // first rule). Raising nothing = E9000.
        if (m_RegionChecks)
        {
            const auto k_Summary = EscapeOf(value.m_References);
            if (BorrowAborted())
            {
                return;
            }
            const bool k_EscapeOnly = !k_Summary.m_TempResource && !k_Summary.m_TempRoot;
            const bool k_Hit = k_Summary.m_TempResource || k_Summary.m_TempRoot || k_Summary.m_MaxScope > level;
            if (k_Hit && k_EscapeOnly && m_Policy.m_Fault == Agni::Borrow::Fault::Close && !m_CloseFaultStore)
            {
                m_CloseFaultStore = span.m_Start;
            }
            if (k_Hit &&
                !(k_EscapeOnly && m_Policy.m_Fault == Agni::Borrow::Fault::Close && m_CloseFaultStore == span.m_Start))
            {
                StoreScan(value.m_References.Check(), level, span, tempStore);
                if (BorrowAborted())
                {
                    return;
                }
                if (!tempStore || k_Summary.m_MaxScope > level)
                {
                    FailBorrow(m_Source, "E9000", "internal error: the replay of a store check raised nothing", span);
                    return;
                }
            }
        }
    }
    else
    {
        StoreScan(m_RegionChecks ? value.m_References.Check() : NoLoans(), level, span, tempStore);
        if (BorrowAborted())
        {
            return;
        }
    }
    StoreValue(state, id, std::move(type), std::move(value), level);
}

void BorrowChecker::StoreScan(const LoanSet& checked, int level, Span span, bool tempStore)
{
    Charge(checked.Size()); // one unit per reference checked
    for (const auto& reference : checked)
    {
        if (BorrowAborted())
        {
            return;
        }
        const auto& path = m_Loans.at(static_cast<size_t>(reference.m_Loan)).m_Path;
        // D2.6 (L-OWN.4a): a temporary stored into a later temporary of the same
        // full expression drops after it in LIFO statement cleanup order.
        const bool k_SameFullExprTemp = tempStore && ActiveTemporaryRoot(path.m_Root);
        if (!k_SameFullExprTemp && m_TemporaryResources.contains(path.m_Root))
        {
            FailBorrowRule(m_Source, diagnostic_rules::temporary_loan, span,
                           "bind the owning temporary before retaining a loan into it", "retain-reference",
                           "The checker cannot keep a temporary owner alive for this loan. "
                           "Name the owner first and borrow from that local.",
                           {},
                           {{"loan", m_Loans.at(static_cast<size_t>(reference.m_Loan)).m_Span,
                             "this reference borrows from a temporary owner"}});
            return;
        }
        if (!k_SameFullExprTemp && m_TemporaryRoots.contains(path.m_Root))
        {
            FailBorrowRule(m_Source, diagnostic_rules::borrow_temporary_receiver, span,
                           "a retained reference cannot borrow a temporary receiver", "retain-reference",
                           "Bind the receiver to a local that outlives the retained reference.", {},
                           {{"loan", m_Loans.at(static_cast<size_t>(reference.m_Loan)).m_Span,
                             "the borrowed value originates here"}});
            return;
        }
        const auto k_Root = m_RootScopes.find(path.m_Root);
        if (k_Root != m_RootScopes.end() && k_Root->second > level)
        {
            FailBorrowRule(m_Source, diagnostic_rules::borrow_storage_escape, span,
                           "a reference cannot escape the lifetime of its source storage", "retain-reference",
                           "Keep the owner alive until the last use of this reference.", {},
                           {{"loan", m_Loans.at(static_cast<size_t>(reference.m_Loan)).m_Span,
                             "the borrowed value originates here"}});
            return;
        }
    }
}

void BorrowChecker::ScopedSpawnScan(const LoanSet& checked, Span span, bool spawnOwnScope)
{
    for (const auto& reference : checked)
    {
        const auto& path = m_Loans.at(static_cast<size_t>(reference.m_Loan)).m_Path;
        if (m_TemporaryResources.contains(path.m_Root) || m_TemporaryRoots.contains(path.m_Root))
        {
            FailBorrowRule(m_Source, diagnostic_rules::borrow_scope_escape, span,
                           "a scoped thread cannot borrow a temporary (S1)", "start-scoped-task",
                           "Borrow from outside the scope body so the owner lives until all "
                           "tasks join.",
                           {},
                           {{"loan", m_Loans.at(static_cast<size_t>(reference.m_Loan)).m_Span,
                             "the borrowed value originates here"}});
            return;
        }
        if (path.m_Root.IsLocal())
        {
            FailBorrowRule(m_Source, diagnostic_rules::borrow_scope_escape, span,
                           "a scoped thread may borrow only what lives outside the scope body "
                           "(S1): this closure borrows a local of the body, which dies before "
                           "the scope joins; move it in with `fn [move x](..)`",
                           "start-scoped-task",
                           "Borrow from outside the scope body so the owner lives until all "
                           "tasks join.",
                           {},
                           {{"loan", m_Loans.at(static_cast<size_t>(reference.m_Loan)).m_Span,
                             "the borrowed value originates here"}});
            return;
        }
        if (path.m_Root.IsParameter() && !spawnOwnScope)
        {
            FailBorrowRule(m_Source, diagnostic_rules::borrow_scoped_input, span,
                           "a scoped thread may borrow only in the closure given to "
                           "`thread::scope` (S1): here the borrowed input may end before the "
                           "scope joins; start it there or move the values in",
                           "start-scoped-task", "Start the task directly in the scope body or pass owned data.", {},
                           {{"loan", m_Loans.at(static_cast<size_t>(reference.m_Loan)).m_Span,
                             "the borrowed value originates here"}});
            return;
        }
    }
}

void BorrowChecker::DeferScan(const LoanSet& checked, Span span)
{
    for (const auto& reference : checked)
    {
        const auto& path = m_Loans.at(static_cast<size_t>(reference.m_Loan)).m_Path;
        if (m_TemporaryResources.contains(path.m_Root))
        {
            FailBorrowRule(m_Source, diagnostic_rules::deferred_loan, span,
                           "bind the owning receiver/temporary before deferring a loan into it", "defer-call",
                           "The loan must last until the deferred call. Declare the owner "
                           "before "
                           "the defer and borrow from it.",
                           {},
                           {{"loan", m_Loans.at(static_cast<size_t>(reference.m_Loan)).m_Span,
                             "the deferred call would borrow this temporary"}});
            return;
        }
        if (m_TemporaryRoots.contains(path.m_Root))
        {
            FailBorrowRule(m_Source, diagnostic_rules::borrow_deferred_temporary, span,
                           "a deferred reference cannot borrow a temporary receiver", "defer-call",
                           "Bind the receiver before deferring the call and keep it "
                           "alive until the block exits.",
                           {},
                           {{"loan", m_Loans.at(static_cast<size_t>(reference.m_Loan)).m_Span,
                             "the borrowed value originates here"}});
            return;
        }
    }
}

void BorrowChecker::StoreValue(State& state, int id, Type type, Value value, int level)
{
    const SiteScope k_SiteScope(Site::Version);
    value.m_Moves.Clear();
    // Mutable callees can change scalar optional storage. Do not retain stale tag
    // facts.
    if (!type.ContainsBorrow() && !m_GenericResults.Tracks(type))
    {
        value = Unknown(type);
    }
    auto pending = value.m_Results;
    if (!value.m_References.Empty())
    {
        state.AddBorrower(id);
        state.Touch(id);
        NoteHolder(value.m_References, id, Agni::Borrow::NoteSite::Store);
    }
    if (!pending.Empty())
    {
        state.AddPending(id);
    }
    state.SetLocal(id, {Local::Status::Ready,
                        std::move(type),
                        std::move(value),
                        level,
                        Local::k_UnknownExecutor,
                        std::move(pending),
                        {}});
    if (auto [at, added] = m_RootScopes.try_emplace(LocalRoot(id), level); added || at->second != level)
    {
        at->second = level;
        ++m_ScopeVersion;
    }
}

} // namespace Agni::BorrowInternal
