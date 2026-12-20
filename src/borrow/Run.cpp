#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>

#include "borrow/Engine.hpp"
#include "borrow/LoanSet.hpp"
#include "borrow/options/BorrowOptions.hpp"
#include "borrow/Work.hpp"
#include "model/Function.hpp"
#include "source/SourceFile.hpp"

namespace Agni::BorrowInternal
{
void BorrowChecker::Run(bool checkCancellation, uint64_t* runCounter)
{
    // Include dense reruns, cancellation checks and default-on instance checks.
    if (runCounter)
    {
        ++*runCounter;
    }
    m_Cancellation = checkCancellation;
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
        FailBorrow(m_Source, "E0002",
                   "borrow analysis of '" + m_Function.m_Name + "' exceeds its work budget (" +
                       std::to_string(BorrowWork()) + " > " + std::to_string(k_Budget) + " for " +
                       std::to_string(k_Bytes) + " source bytes); split the function or pass --borrow-work-scale 0",
                   m_Function.m_Span);
        return;
    }
    if (BorrowAborted())
    {
        return;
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
