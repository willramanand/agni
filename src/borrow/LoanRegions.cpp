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
#include "model/Unit.hpp"

namespace Agni::BorrowInternal
{

auto BorrowChecker::StaticLifetimeRoot(Root root) const -> bool
{
    if (root.IsLocal() || root.IsParameter())
    {
        return false;
    }
    const auto k_Index = static_cast<size_t>(root.Symbol());
    if (k_Index >= m_GlobalNames.size())
    {
        return false;
    }
    const std::string& linkName = *m_GlobalNames[k_Index];
    if (linkName == k_StaticTextName)
    {
        return true;
    }
    if (linkName.empty())
    {
        return false;
    }
    for (const auto& unit : m_Program.m_Units)
    {
        if (!unit)
        {
            continue;
        }
        for (const auto& global : unit->m_Module.m_Globals)
        {
            if (global.m_LinkName == linkName)
            {
                return global.m_IsStatic && !global.m_MutableBinding && !global.m_PerThread && !global.m_CExtern;
            }
        }
    }
    return false;
}

auto BorrowChecker::Active(const State& state, int ignoreLocal, std::optional<size_t> heldLimit) const
    -> BorrowChecker::Live
{
    Live result;
    const auto k_Add = [&](const Reference& reference, bool certain)
    {
        Charge(1);
        result.m_All.Merge(reference.m_Permits);
        if (certain)
        {
            result.m_Certain.Merge(reference.m_Permits);
        }
    };
    Charge(1 + state.Borrowers().Size() + state.Deferred().size());
    for (const int k_Id : state.Borrowers())
    {
        const auto* local = state.Local(k_Id);
        if (!local || k_Id == ignoreLocal || local->m_Status == Local::Status::Moved)
        {
            continue;
        }
        for (const auto& reference : local->m_Value.m_References.Check())
        {
            k_Add(reference, local->m_Status == Local::Status::Ready && CertainReference(local->m_Value, reference));
        }
    }
    if (CloseCheck())
    {
        // Test hook: the holder index must cover every local that holds a
        // reference, but for the sparse engine's stale references (not indexed,
        // outside A; sp6d4 D186).
        state.ForEachLocal(
            [&](int id, const Local& local)
            {
                if (!local.m_Value.m_References.Empty() && !state.Borrowers().Contains(id) &&
                    (m_Engine != Agni::Borrow::Engine::Sparse || m_Liveness->Addressed(id)))
                {
                    FailBorrow(m_Source, "E9000",
                               "internal error: a reference holder is missing from the holder "
                               "index",
                               m_Function.m_Span);
                }
            });
        if (BorrowAborted())
        {
            return result;
        }
    }
    for (const auto& action : state.Deferred())
    {
        for (const auto& value : action.m_Arguments)
        {
            for (const auto& reference : value.m_References.Check())
            {
                k_Add(reference, action.m_Certain && CertainReference(value, reference));
            }
        }
    }
    for (size_t i = 0; i < std::min(state.Held().size(), heldLimit.value_or(state.Held().size())); ++i)
    {
        const auto& held = state.Held()[i];
        if (!held.m_Value)
        {
            k_Add(held.m_Reference, held.m_Certain);
            continue;
        }
        // D165: certain only for a lone reference (certain_reference checks there
        // is one)
        for (const auto& reference : held.m_Value->m_References.Check())
        {
            k_Add(reference, held.m_Certain && CertainReference(*held.m_Value, reference));
        }
    }
    return result;
}

auto BorrowChecker::PermitsOf(const RefSet& refs) -> IdSet
{
    if (WorkStopped())
    {
        return {};
    }
    const SiteScope k_SiteScope(Site::Region);
    const RefRegions::Handle k_Region = refs.Region();
    if (!k_Region)
    {
        return {};
    }
    IdSet result;
    const auto k_Found = m_PermitMemo.find(k_Region);
    if (k_Found != m_PermitMemo.end() && k_Found->second.m_Generation == k_Region->m_Generation)
    {
        Charge(1);
        if (WorkStopped())
        {
            return {};
        }
        result = k_Found->second.m_Permits;
    }
    else
    {
        result = PermitFold(k_Region);
        if (WorkStopped())
        {
            return {};
        }
        if (m_Policy.m_Fault == Agni::Borrow::Fault::PermitFold)
        {
            result.Insert(INT32_MAX); // no body reaches that loan id
        }
    }
    // CROSSCHECK (off the meter, like escape_of): hit or fold == the
    // per-reference permit scan of the materialized set (E9000 on a difference).
    if (SparseCrosscheck())
    {
        const MeterPause k_Pause;
        IdSet scan;
        for (const auto& reference : refs.Check())
        {
            scan.Merge(reference.m_Permits);
        }
        if (scan != result)
        {
            FailBorrow(m_Source, "E9000",
                       "internal error: the permit fold differs from the per-reference "
                       "scan",
                       m_Function.m_Span);
            return {};
        }
    }
    return result;
}

auto BorrowChecker::PermitFold(RefRegions::Handle region) -> IdSet
{
    Charge(1);
    if (WorkStopped())
    {
        return {};
    }
    return m_RegionTable.Fold<IdSet>(
        region,
        [this](RefRegions::Handle at) -> const IdSet*
        {
            const auto k_Memo = m_PermitMemo.find(at);
            return k_Memo != m_PermitMemo.end() && k_Memo->second.m_Generation == at->m_Generation
                       ? &k_Memo->second.m_Permits
                       : nullptr;
        },
        [this](RefRegions::Handle at, const IdSet& permits)
        {
            BorrowUndo::NoteFill(m_PermitMemo, at);
            m_PermitMemo[at] = {at->m_Generation, permits};
        },
        [](const LoanSet& base)
        {
            IdSet permits;
            for (const auto& reference : base)
            {
                if (WorkStopped())
                {
                    return permits;
                }
                Charge(1);
                if (WorkStopped())
                {
                    return permits;
                }
                permits.Merge(reference.m_Permits);
            }
            return permits;
        },
        [](IdSet& into, const IdSet& from)
        {
            into.Merge(from);
        },
        false, WorkStopped);
}

auto BorrowChecker::EscapeExplicit(const LoanSet& refs) -> EscapeSummary
{
    const SiteScope k_SiteScope(Site::Region);
    EscapeSummary summary;
    const std::optional<Root> k_Origin =
        m_Function.m_BorrowSource
            ? std::optional<Root>(Root::Parameter(m_Function.m_Parameters[*m_Function.m_BorrowSource].m_Symbol))
            : std::nullopt;
    for (const auto& reference : refs)
    {
        if (WorkStopped())
        {
            return {};
        }
        Charge(1);
        if (WorkStopped())
        {
            return {};
        }
        const auto& root = m_Loans.at(static_cast<size_t>(reference.m_Loan)).m_Path.m_Root;
        summary.m_Foreign =
            summary.m_Foreign || (k_Origin && root != *k_Origin && !StaticLifetimeRoot(root) && !MoreSourceRoot(root));
        summary.m_TempResource = summary.m_TempResource || m_TemporaryResources.contains(root);
        summary.m_TempRoot = summary.m_TempRoot || m_TemporaryRoots.contains(root);
        if (const auto k_Found = m_RootScopes.find(root); k_Found != m_RootScopes.end())
        {
            summary.m_MaxScope = std::max(summary.m_MaxScope, k_Found->second);
        }
    }
    return summary;
}

auto BorrowChecker::EscapeOf(const RefSet& refs) -> EscapeSummary
{
    const SiteScope k_SiteScope(Site::Region);
    const RefRegions::Handle k_Region = refs.Region();
    if (!k_Region)
    {
        return {};
    }
    EscapeSummary summary;
    const auto k_Found = m_EscapeMemo.find(k_Region);
    if (k_Found != m_EscapeMemo.end() && k_Found->second.m_Generation == k_Region->m_Generation &&
        k_Found->second.m_Scopes == m_ScopeVersion)
    {
        Charge(1);
        summary = k_Found->second.m_Summary;
    }
    else
    {
        // D432: fold the region DAG; every region visited gets its (generation,
        // scope_version) entry, so the next region built on it misses only its own
        // edges.
        Charge(1);
        summary = m_RegionTable.Fold<EscapeSummary>(
            k_Region,
            [this](RefRegions::Handle at) -> const EscapeSummary*
            {
                const auto k_Memo = m_EscapeMemo.find(at);
                return k_Memo != m_EscapeMemo.end() && k_Memo->second.m_Generation == at->m_Generation &&
                               k_Memo->second.m_Scopes == m_ScopeVersion
                           ? &k_Memo->second.m_Summary
                           : nullptr;
            },
            [this](RefRegions::Handle at, const EscapeSummary& value)
            {
                BorrowUndo::NoteFill(m_EscapeMemo, at);
                m_EscapeMemo[at] = {at->m_Generation, m_ScopeVersion, value};
            },
            [this](const LoanSet& base)
            {
                return EscapeExplicit(base);
            },
            JoinEscape, false, WorkStopped);
    }
    if (WorkStopped())
    {
        return {};
    }
    if (SparseCrosscheck())
    {
        const MeterPause k_Pause;
        if (summary != EscapeExplicit(refs.Check()))
        {
            FailBorrow(m_Source, "E9000",
                       "internal error: the escape summary differs from the per-reference "
                       "scan",
                       m_Function.m_Span);
            return {};
        }
    }
    return summary;
}

auto BorrowChecker::ActiveH(const State& state, int ignoreLocal, std::optional<size_t> heldLimit) -> IdSet
{
    if (WorkStopped())
    {
        return {};
    }
    IdSet all;
    Charge(1 + state.Borrowers().Size() + state.Deferred().size());
    if (WorkStopped())
    {
        return {};
    }
    for (const int k_Id : state.Borrowers())
    {
        if (WorkStopped())
        {
            return {};
        }
        const auto* local = state.Local(k_Id);
        if (!local || k_Id == ignoreLocal || local->m_Status == Local::Status::Moved)
        {
            continue;
        }
        all.Merge(PermitsOf(local->m_Value.m_References));
    }
    if (WorkStopped())
    {
        return {};
    }
    if (CloseCheck())
    {
        state.ForEachLocal(
            [&](int id, const Local& local)
            {
                if (!local.m_Value.m_References.Empty() && !state.Borrowers().Contains(id) && m_Liveness->Addressed(id))
                {
                    FailBorrow(m_Source, "E9000",
                               "internal error: a reference holder is missing from the holder "
                               "index",
                               m_Function.m_Span);
                }
            });
        if (BorrowAborted())
        {
            return {};
        }
    }
    for (const auto& action : state.Deferred())
    {
        for (const auto& value : action.m_Arguments)
        {
            if (WorkStopped())
            {
                return {};
            }
            all.Merge(PermitsOf(value.m_References));
        }
    }
    for (size_t i = 0; i < std::min(state.Held().size(), heldLimit.value_or(state.Held().size())); ++i)
    {
        if (WorkStopped())
        {
            return {};
        }
        const auto& held = state.Held()[i];
        if (!held.m_Value)
        {
            Charge(1);
            if (WorkStopped())
            {
                return {};
            }
            all.Merge(held.m_Reference.m_Permits);
            continue;
        }
        all.Merge(PermitsOf(held.m_Value->m_References));
    }
    if (WorkStopped())
    {
        return {};
    }
    if (SparseCrosscheck() &&
        [&]
        {
            const MeterPause k_Pause;
            return all != Active(state, ignoreLocal, heldLimit).m_All;
        }())
    {
        if (!BorrowAborted())
        {
            FailBorrow(m_Source, "E9000", "internal error: the H query differs from the explicit live loans",
                       m_Function.m_Span);
        }
        return {};
    }
    if (BorrowAborted())
    {
        return {};
    }
    return all;
}

auto BorrowChecker::HeldNow(RefRegions::Handle at, const State& state, const CHolders& holders) -> bool
{
    const SiteScope k_SiteScope(Site::Region);
    bool deferred = false;
    bool held = false;
    for (const int k_Key : at->m_Holders)
    {
        Charge(1);
        if (k_Key == RefRegions::k_Deferred)
        {
            deferred = true;
        }
        else if (k_Key == RefRegions::k_Held)
        {
            held = true;
        }
        else if (const auto* local = state.Local(k_Key);
                 local && k_Key != holders.m_IgnoreLocal && local->m_Status != Local::Status::Moved &&
                 local->m_Value.m_References.Region() == at && state.Borrowers().Contains(k_Key))
        {
            return true;
        }
    }
    if (deferred)
    {
        Charge(state.Deferred().size());
        for (const auto& action : state.Deferred())
        {
            for (const auto& value : action.m_Arguments)
            {
                if (value.m_References.Region() == at)
                {
                    return true;
                }
            }
        }
    }
    if (held)
    {
        Charge(holders.m_HeldCount);
        for (size_t i = 0; i < holders.m_HeldCount; ++i)
        {
            const auto& entry = state.Held()[i];
            if (entry.m_Value && entry.m_Value->m_References.Region() == at)
            {
                return true;
            }
        }
    }
    return false;
}

void BorrowChecker::CheckHolderIndex(const State& state, const CHolders& holders) const
{
    const RefRegions* table = CurrentRefRegions();
    const auto k_Listed = [&](RefRegions::Handle region, int key)
    {
        if (region && !table->ListsHolder(region, key))
        {
            FailBorrow(m_Source, "E9000",
                       "internal error: a live holder is missing from the region holders "
                       "index",
                       m_Function.m_Span);
        }
    };
    for (const int k_Id : state.Borrowers())
    {
        const auto* local = state.Local(k_Id);
        if (local && k_Id != holders.m_IgnoreLocal && local->m_Status != Local::Status::Moved)
        {
            k_Listed(local->m_Value.m_References.Region(), k_Id);
        }
    }
    for (const auto& action : state.Deferred())
    {
        for (const auto& value : action.m_Arguments)
        {
            k_Listed(value.m_References.Region(), RefRegions::k_Deferred);
        }
    }
    for (size_t i = 0; i < holders.m_HeldCount; ++i)
    {
        const auto& entry = state.Held()[i];
        if (entry.m_Value)
        {
            k_Listed(entry.m_Value->m_References.Region(), RefRegions::k_Held);
        }
    }
}

void BorrowChecker::IndexBases(const RefRegions& table)
{
    const SiteScope k_SiteScope(Site::Interval);
    const auto& made = table.MadeBases();
    if (m_BasesIndexed < made.size())
    {
        BorrowUndo::NoteValue(m_BasesIndexed);
    }
    for (; m_BasesIndexed < made.size(); ++m_BasesIndexed)
    {
        if (WorkStopped())
        {
            return;
        }
        Charge(1);
        if (WorkStopped())
        {
            return;
        }
        const auto& base = made[m_BasesIndexed]->m_Base;
        if (!base.has_value())
        {
            continue;
        }
        for (const auto& reference : *base)
        {
            BorrowUndo::NoteAppend(m_LoanBases, reference.m_Loan);
            auto& bases = m_LoanBases[reference.m_Loan];
            if (bases.empty() || bases.back() != made[m_BasesIndexed])
            {
                bases.push_back(made[m_BasesIndexed]);
            }
        }
    }
}

auto BorrowChecker::LiveC(const std::vector<int>& candidates, const State& state, const CHolders& holders,
                          const RefRegions& table) -> IdSet
{
    const SiteScope k_SiteScope(Site::Region);
    IdSet live;
    const std::unordered_set<int> k_Wanted(candidates.begin(), candidates.end());
    Charge(1 + candidates.size());
    const auto k_Take = [&](const IdSet& permits)
    {
        if (WorkStopped())
        {
            return;
        }
        if (permits.Size() < k_Wanted.size())
        {
            Charge(permits.Size());
            if (WorkStopped())
            {
                return;
            }
            for (const int k_Id : permits)
            {
                if (k_Wanted.contains(k_Id))
                {
                    live.Insert(k_Id);
                }
            }
        }
        else
        {
            Charge(k_Wanted.size());
            if (WorkStopped())
            {
                return;
            }
            for (const int k_Id : candidates)
            {
                if (permits.Contains(k_Id))
                {
                    live.Insert(k_Id);
                }
            }
        }
    };
    for (size_t i = 0; i < holders.m_HeldCount; ++i)
    {
        const auto& entry = state.Held()[i];
        if (!entry.m_Value)
        {
            k_Take(entry.m_Reference.m_Permits);
        }
    }
    std::vector<RefRegions::Handle> stack;
    std::unordered_set<int> closure(candidates.begin(), candidates.end());
    std::vector<int> loansToVisit(candidates.begin(), candidates.end());
    while (!loansToVisit.empty())
    {
        if (WorkStopped())
        {
            return {};
        }
        const int k_Loan = loansToVisit.back();
        loansToVisit.pop_back();
        Charge(1);
        if (const auto k_Found = m_LoanBases.find(k_Loan); k_Found != m_LoanBases.end())
        {
            stack.insert(stack.end(), k_Found->second.begin(), k_Found->second.end());
        }
        if (const auto k_Children = m_LoanChildren.find(k_Loan); k_Children != m_LoanChildren.end())
        {
            for (const int k_Child : k_Children->second)
            {
                if (closure.insert(k_Child).second)
                {
                    loansToVisit.push_back(k_Child);
                }
            }
        }
    }
    std::unordered_set<RefRegions::Handle> seen;
    while (!stack.empty() && live.Size() < k_Wanted.size())
    {
        if (WorkStopped())
        {
            return {};
        }
        const RefRegions::Handle k_At = stack.back();
        stack.pop_back();
        if (!seen.insert(k_At).second)
        {
            continue;
        }
        Charge(1);
        if (WorkStopped())
        {
            return {};
        }
        if (!k_At->m_Holders.empty() && HeldNow(k_At, state, holders))
        {
            for (const auto& reference : table.Materialize(k_At, WorkStopped))
            {
                if (WorkStopped())
                {
                    return {};
                }
                k_Take(reference.m_Permits);
            }
        }
        if (WorkStopped())
        {
            return {};
        }
        stack.insert(stack.end(), k_At->m_Ups.begin(), k_At->m_Ups.end());
    }
    return live;
}

auto BorrowChecker::ActiveC(const Access& place, bool write, const State& state) -> IdSet
{
    const SiteScope k_SiteScope(Site::Interval);
    const RefRegions* table = CurrentRefRegions();
    const auto k_Root = m_LoansByRoot.find(place.m_Path.m_Root);
    if (!table || k_Root == m_LoansByRoot.end())
    {
        return {};
    }
    std::vector<int> candidates;
    for (const int k_Id : k_Root->second)
    {
        if (WorkStopped())
        {
            return {};
        }
        Charge(1);
        if (WorkStopped())
        {
            return {};
        }
        if (!place.m_Permits.Contains(k_Id) && Conflicting(place, write, k_Id))
        {
            candidates.push_back(k_Id);
        }
    }
    if (candidates.empty())
    {
        return {};
    }
    IndexBases(*table);
    const CHolders k_Holders = MakeCHolders(state, place.m_IgnoreLocal, place.m_HeldLimit);
    return LiveC(candidates, state, k_Holders, *table);
}

auto BorrowChecker::OutlivingC(const State& state, int level, const std::vector<Root>& roots) -> const Loan*
{
    const SiteScope k_SiteScope(Site::Interval);
    const RefRegions* table = CurrentRefRegions();
    if (!table)
    {
        return nullptr;
    }
    std::vector<int> candidates;
    for (const Root& closing : roots)
    {
        if (WorkStopped())
        {
            return nullptr;
        }
        const auto k_Root = m_LoansByRoot.find(closing);
        const auto k_Declared = m_RootScopes.find(closing);
        if (k_Root == m_LoansByRoot.end() || k_Declared == m_RootScopes.end() || k_Declared->second < level)
        {
            continue;
        }
        Charge(k_Root->second.size());
        candidates.insert(candidates.end(), k_Root->second.begin(), k_Root->second.end());
    }
    if (candidates.empty())
    {
        return nullptr;
    }
    IndexBases(*table);
    const CHolders k_Holders = MakeCHolders(state, -1, std::nullopt);
    const IdSet k_Live = LiveC(candidates, state, k_Holders, *table);
    return k_Live.Empty() ? nullptr : &m_Loans.at(static_cast<size_t>(*k_Live.begin()));
}

} // namespace Agni::BorrowInternal
