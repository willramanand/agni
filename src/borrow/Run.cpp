#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "borrow/Engine.hpp"
#include "borrow/LoanSet.hpp"
#include "borrow/options/BorrowOptions.hpp"
#include "borrow/Work.hpp"
#include "model/Function.hpp"
#include "source/SourceFile.hpp"

namespace Agni::BorrowInternal
{
void BorrowChecker::AttachBudgetNotes(Diagnostic& diag, uint64_t budget) const
{
    struct HotSpot
    {
        Span m_Span;
        uint64_t m_Units;
    };
    std::vector<HotSpot> spots;
    spots.reserve(m_StatementWork.size());
    for (const auto& [k_Key, k_Units] : m_StatementWork)
    {
        if (k_Units == 0)
        {
            continue;
        }
        const Span k_Span{static_cast<size_t>(k_Key >> 32u), static_cast<size_t>(k_Key & 0xFFFFFFFFu)};
        if (k_Span.m_End <= k_Span.m_Start || k_Span.m_End > m_Source.m_Text.size())
        {
            continue;
        }
        spots.push_back({k_Span, k_Units});
    }
    std::sort(spots.begin(), spots.end(),
              [](const HotSpot& a, const HotSpot& b)
              {
                  if (a.m_Units != b.m_Units)
                  {
                      return a.m_Units > b.m_Units;
                  }
                  if (a.m_Span.m_Start != b.m_Span.m_Start)
                  {
                      return a.m_Span.m_Start < b.m_Span.m_Start;
                  }
                  return a.m_Span.m_End < b.m_Span.m_End;
              });
    const size_t k_TopCount = std::min<size_t>(spots.size(), 3);
    for (size_t i = 0; i < k_TopCount; ++i)
    {
        const uint64_t k_Pct = budget > 0 ? std::min<uint64_t>(100, (spots[i].m_Units * 100) / budget) : 0;
        diag.m_Related.push_back({m_Source.Locate(spots[i].m_Span), "costliest borrow-check statement #" +
                                                                        std::to_string(i + 1) + ": " +
                                                                        std::to_string(spots[i].m_Units) + " units (" +
                                                                        std::to_string(k_Pct) + "% of budget)"});
    }
    const auto& sites = SiteUnits();
    std::string breakdown = "borrow-check work breakdown: liveness=" + std::to_string(m_LivenessWork) +
                            ", other=" + std::to_string(sites[static_cast<size_t>(Site::Other)]) +
                            ", version=" + std::to_string(sites[static_cast<size_t>(Site::Version)]) +
                            ", edge=" + std::to_string(sites[static_cast<size_t>(Site::Edge)]) +
                            ", interval=" + std::to_string(sites[static_cast<size_t>(Site::Interval)]) +
                            ", region=" + std::to_string(sites[static_cast<size_t>(Site::Region)]);
    diag.m_Related.push_back({m_Source.Locate(m_Function.m_Span), std::move(breakdown)});
}

void BorrowChecker::Run(bool checkCancellation, uint64_t* runCounter)
{
    // Include dense reruns, cancellation checks and default-on instance checks.
    if (runCounter)
    {
        ++*runCounter;
    }
    m_Cancellation = checkCancellation;
    m_StatementWork.clear();
    m_LivenessWork = 0;
    BorrowWork() = m_Spent;
    SiteUnits() = {};
    SiteUnits()[static_cast<size_t>(Site::Other)] = m_Spent; // split sums to `units`
    ReviveCount() = 0;
    const uint64_t k_Bytes = m_Function.m_Span.m_End - m_Function.m_Span.m_Start;
    const uint64_t k_Budget = WorkBudget(k_Bytes, BorrowWorkScale());
    struct Budget
    {
        explicit Budget(uint64_t units)
        {
            BorrowBudget() = units;
        }
        Budget(const Budget&) = delete;
        auto operator=(const Budget&) -> Budget& = delete;
        ~Budget()
        {
            BorrowBudget() = UINT64_MAX;
        }
    } const k_ScopeBudget(k_Budget);
    struct Pools
    {
        BorrowPlace::IdPool* m_Ids;
        LoanPool* m_Loans;
        Pools(BorrowPlace::IdPool& ids, LoanPool& loans)
            : m_Ids(std::exchange(IdPool(), &ids)), m_Loans(std::exchange(CurrentLoanPool(), &loans))
        {
        }
        Pools(const Pools&) = delete;
        auto operator=(const Pools&) -> Pools& = delete;
        ~Pools()
        {
            IdPool() = m_Ids;
            CurrentLoanPool() = m_Loans;
        }
    } const k_ScopePools(m_IdTable, m_LoanTable);
    struct Symbolic
    { // sp6e2: RefSets are region handles while this run is
      // sparse
        RegionContext m_Saved;
        explicit Symbolic(RegionContext context) : m_Saved(std::exchange(CurrentRegions(), context))
        {
        }
        Symbolic(const Symbolic&) = delete;
        auto operator=(const Symbolic&) -> Symbolic& = delete;
        ~Symbolic()
        {
            CurrentRegions() = m_Saved;
        }
    } const k_ScopeSymbolic({m_Engine == Agni::Borrow::Engine::Sparse ? &m_RegionTable : nullptr, m_Policy.m_Crosscheck,
                             m_Policy.m_SkippedSite});
    struct Mask
    { // D186: stale references masked while this run is sparse
        bool m_Saved;
        explicit Mask(bool on) : m_Saved(std::exchange(StaleMasked(), on))
        {
        }
        Mask(const Mask&) = delete;
        auto operator=(const Mask&) -> Mask& = delete;
        ~Mask()
        {
            StaleMasked() = m_Saved;
        }
    } const k_ScopeMask(m_Engine == Agni::Borrow::Engine::Sparse);
    BorrowAbort() = BorrowAbort::None;
    Analyse();
    if (BorrowAbort() == BorrowAbort::AddressedMiss)
    {
        return;
    }
    if (BorrowAbort() == BorrowAbort::None)
    {
        m_GenericResults.Publish(m_Source);
    }
    if (BorrowAbort() == BorrowAbort::WorkBudget)
    {
        BorrowAbort() = BorrowAbort::None;
        Diagnostic diag{"E0002",
                        "borrow analysis of '" + m_Function.m_Name + "' exceeds its work budget (" +
                            std::to_string(BorrowWork()) + " > " + std::to_string(k_Budget) + " for " +
                            std::to_string(k_Bytes) +
                            " source bytes); split the function or pass --borrow-work-scale 0",
                        m_Function.m_Span, m_Source.Locate(m_Function.m_Span)};
        AttachBudgetNotes(diag, k_Budget);
        FailBorrow(m_Source, std::move(diag));
        return;
    }
    if (BorrowAborted())
    {
        return;
    }
    // SEQ 54: warn at >= 70% of the borrow work budget before a small edit trips E0002.
    if (k_Budget != UINT64_MAX && !m_Cancellation && !m_OracleSink)
    {
        const uint64_t k_WarnThreshold = (k_Budget / 10) * 7;
        if (BorrowWork() >= k_WarnThreshold)
        {
            const uint64_t k_Pct = std::min<uint64_t>(100, (BorrowWork() * 100) / k_Budget);
            Diagnostic warn{"W0978",
                            "borrow analysis of '" + m_Function.m_Name + "' used " + std::to_string(k_Pct) +
                                "% of its work budget (" + std::to_string(BorrowWork()) + " / " +
                                std::to_string(k_Budget) + " for " + std::to_string(k_Bytes) +
                                " source bytes); split the function before it hits E0002",
                            m_Function.m_Span, m_Source.Locate(m_Function.m_Span)};
            AttachBudgetNotes(warn, k_Budget);
            m_Source.m_Warnings.push_back(std::move(warn));
        }
    }
    // Only reached when analyse() returned with no abort, so the fault hits
    // exactly the bodies analyse() raised nothing on; a rejected body keeps its
    // own error. Raising it before analyse() would leave replaces_parameters
    // unsized, and the E0210 destructor pass indexes [0]
    // (history.md#hardening-debt, sp6b).
    if (m_Engine == Agni::Borrow::Engine::Sparse && m_Policy.m_Fault != Agni::Borrow::Fault::Off &&
        m_Policy.m_Fault != Agni::Borrow::Fault::Addressed && m_Policy.m_Fault != Agni::Borrow::Fault::Close &&
        m_Policy.m_Fault != Agni::Borrow::Fault::Oracle && m_Policy.m_Fault != Agni::Borrow::Fault::Lost)
    {
        FailBorrow(m_Source, "E9000",
                   "internal error: forced sparse borrow-engine fault in '" + m_Function.m_Name +
                       "' (AGNI_INTERNAL_BORROW_SPARSE_FAULT=" + Agni::Borrow::FaultName(m_Policy.m_Fault) + ")",
                   m_Function.m_Span);
    }
}
} // namespace Agni::BorrowInternal
