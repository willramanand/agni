#include "borrow/Replay.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "borrow/Engine.hpp"
#include "borrow/Facts.hpp"
#include "borrow/options/BorrowOptions.hpp"
#include "borrow/Results.hpp"
#include "borrow/Work.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "source/SourceFile.hpp"

namespace Agni::BorrowInternal
{

// Activates this thread's TypeFlags memo for the body checks of a check_borrows
// run.
class TypeFlagsScope
{
    TypeFlagsMemo* m_Outer = g_ActiveTypeFlags;

public:
    explicit TypeFlagsScope(const Program& program)
    {
        if (program.m_BorrowRun == 0 || (m_Outer && TypeFlagsRun(*m_Outer) != program.m_BorrowRun))
        {
            g_ActiveTypeFlags = nullptr; // outside a run, or nested in another program's
            return;
        }
        if (m_Outer)
        {
            return; // nested in this run's own scope
        }
        g_ActiveTypeFlags = TypeFlagsForRun(program.m_BorrowRun);
    }
    TypeFlagsScope(const TypeFlagsScope&) = delete;
    auto operator=(const TypeFlagsScope&) -> TypeFlagsScope& = delete;
    ~TypeFlagsScope()
    {
        g_ActiveTypeFlags = m_Outer;
    }
};

auto ElapsedMicros(std::chrono::steady_clock::time_point start) -> uint64_t
{
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count());
}
auto TryCheckBody(Source& source, Function& function, Program& program, const Agni::Borrow::BorrowOptions& policy,
                  uint64_t* runCounter, Replay& replay, const ReceiverViewLookup* receiverViews, size_t currentUnit,
                  bool cancellation, BorrowResults::Edges* resultCalls) -> bool
{
    const TypeFlagsScope k_FlagsScope(program);
    const Agni::Borrow::Engine k_Engine = policy.m_Engine;
    const size_t k_First = source.m_Diagnostics.size();
    const size_t k_FirstWarn = source.m_Warnings.size();
    // The facts sink's sizes before the body, so a replay can drop the sparse
    // run's facts.
    struct FactsMark
    {
        BorrowFacts* m_Facts = BorrowFactsSink();
        size_t m_Moves = m_Facts ? m_Facts->m_Moves.size() : 0, m_Loans = m_Facts ? m_Facts->m_Loans.size() : 0,
               m_Uses = m_Facts ? m_Facts->m_Uses.size() : 0;
        void Cut() const
        {
            if (m_Facts)
            {
                m_Facts->m_Moves.erase(m_Facts->m_Moves.begin() + static_cast<std::ptrdiff_t>(m_Moves),
                                       m_Facts->m_Moves.end());
                m_Facts->m_Loans.erase(m_Facts->m_Loans.begin() + static_cast<std::ptrdiff_t>(m_Loans),
                                       m_Facts->m_Loans.end());
                m_Facts->m_Uses.erase(m_Facts->m_Uses.begin() + static_cast<std::ptrdiff_t>(m_Uses),
                                      m_Facts->m_Uses.end());
            }
        }
    } const k_Mark;
    if (policy.UseDenseForSmallBody(function.m_Span.m_End - function.m_Span.m_Start))
    {
        BorrowAbort() = BorrowAbort::None;
        BorrowChecker(source, function, program, policy, Agni::Borrow::Engine::Dense, 0, receiverViews, currentUnit,
                      resultCalls)
            .Run(cancellation, runCounter);
        if (!BorrowAborted())
        {
            replay.m_Small = true;
            return true;
        }
        if (source.m_Diagnostics.size() <= k_First || LastFailure().m_Source != &source ||
            source.m_Diagnostics[k_First].m_Code != "E0002")
        {
            replay.m_Small = true;
            return false; // the dense verdict is the oracle's: the body's result
        }
        // Dense out of budget: the sparse run below decides, on a fresh meter (the
        // log keeps only the sparse units; the refused dense attempt is bounded by
        // one budget).
        source.m_Diagnostics.erase(source.m_Diagnostics.begin() + static_cast<std::ptrdiff_t>(k_First),
                                   source.m_Diagnostics.end());
        source.m_Warnings.erase(source.m_Warnings.begin() + static_cast<std::ptrdiff_t>(k_FirstWarn),
                                source.m_Warnings.end());
        k_Mark.Cut();
    }
    BorrowAbort() = BorrowAbort::None;
    BorrowChecker(source, function, program, policy, k_Engine, 0, receiverViews, currentUnit, resultCalls)
        .Run(cancellation, runCounter);
    if (!BorrowAborted())
    {
        return true;
    }
    if (BorrowAbort() != BorrowAbort::AddressedMiss)
    {
        if (k_Engine != Agni::Borrow::Engine::Sparse || source.m_Diagnostics.size() <= k_First ||
            LastFailure().m_Source != &source || source.m_Diagnostics[k_First].m_Code == "E0002" ||
            (source.m_Diagnostics[k_First].m_Code == "E9000" && policy.m_Fault != Agni::Borrow::Fault::Replay &&
             policy.m_Fault != Agni::Borrow::Fault::ReplayStop))
        {
            return false;
        }
    }
    if (BorrowAbort() == BorrowAbort::AddressedMiss)
    {
        BorrowAbort() = BorrowAbort::None;
        // D188: the dense rerun's result is the body's whole result (verdict,
        // diagnostics, facts). D403: it gets the full per-body budget once (a fresh
        // meter, not D184's shared one), so a body the dense engine alone accepts
        // is never refused for the sparse run's partial work; total <= 2 budgets,
        // still bounded. The log keeps both runs' units.
        source.m_Diagnostics.erase(source.m_Diagnostics.begin() + static_cast<std::ptrdiff_t>(k_First),
                                   source.m_Diagnostics.end());
        source.m_Warnings.erase(source.m_Warnings.begin() + static_cast<std::ptrdiff_t>(k_FirstWarn),
                                source.m_Warnings.end());
        k_Mark.Cut();
        replay.m_AddressedMiss = true;
        // The sparse partial joins the meter on every exit, a rerun that rejects
        // (Stop, E0002 included) too: the log's units are both runs' either way.
        struct Carry
        {
            uint64_t m_Partial = BorrowWork();
            Carry() = default;
            Carry(const Carry&) = delete;
            auto operator=(const Carry&) -> Carry& = delete;
            ~Carry()
            {
                BorrowWork() = std::min(BorrowWork(), UINT64_MAX - m_Partial) + m_Partial;
            }
        } const k_Carry;
        replay.m_MissPartial = k_Carry.m_Partial;
        BorrowChecker rerun(source, function, program, policy, Agni::Borrow::Engine::Dense, 0, receiverViews,
                            currentUnit, resultCalls);
        rerun.AfterAddressedMiss();
        rerun.Run(cancellation, runCounter);
        return !BorrowAborted();
    }
    const auto k_Offset = static_cast<std::ptrdiff_t>(k_First);
    std::vector<Diagnostic> sparse(source.m_Diagnostics.begin() + k_Offset, source.m_Diagnostics.end());
    source.m_Diagnostics.erase(source.m_Diagnostics.begin() + k_Offset, source.m_Diagnostics.end());
    source.m_Warnings.erase(source.m_Warnings.begin() + static_cast<std::ptrdiff_t>(k_FirstWarn),
                            source.m_Warnings.end());
    k_Mark.Cut();
    replay.m_SparseFirst = sparse.front();
    replay.m_SparseUnits = BorrowWork();
    const auto k_Start = std::chrono::steady_clock::now();
    // The replay continues the sparse run's meter (one budget per body, not two).
    // A replay that runs out of it keeps the sparse diagnostics: the body is
    // rejected either way, and the sparse error is real, where E0002 would only
    // say the diagnostic got too expensive; the borrow log records the cut
    // ("out":true). Any other Stop (E9000 from a check hook, a failure in another
    // source) is the replay's own verdict and propagates unchanged; a Stop that
    // added nothing here gets the sparse diagnostics back, so the rejected body
    // keeps one.
    if (policy.m_Fault == Agni::Borrow::Fault::ReplayStop)
    {
        replay.m_Micros = ElapsedMicros(k_Start);
        source.m_Diagnostics.insert(source.m_Diagnostics.end(), sparse.begin(), sparse.end());
        RecordStop();
        return false;
    }
    BorrowAbort() = BorrowAbort::None;
    BorrowChecker(source, function, program, policy, Agni::Borrow::Engine::Dense, replay.m_SparseUnits, receiverViews,
                  currentUnit, resultCalls)
        .Run(cancellation, runCounter);
    if (BorrowAborted())
    {
        if (source.m_Diagnostics.size() <= k_First || LastFailure().m_Source != &source ||
            source.m_Diagnostics[k_First].m_Code != "E0002")
        {
            replay.m_Micros = ElapsedMicros(k_Start);
            if (source.m_Diagnostics.size() <= k_First)
            {
                source.m_Diagnostics.insert(source.m_Diagnostics.end(), sparse.begin(), sparse.end());
            }
            return false;
        }
        source.m_Diagnostics.erase(source.m_Diagnostics.begin() + k_Offset, source.m_Diagnostics.end());
        replay.m_OutOfBudget = true;
    }
    replay.m_Micros = ElapsedMicros(k_Start);
    source.m_Diagnostics.insert(source.m_Diagnostics.end(), sparse.begin(), sparse.end());
    RecordStop();
    return false;
}

void CheckBody(Source& source, Function& function, Program& program, const Agni::Borrow::BorrowOptions& policy,
               uint64_t* runCounter, Replay& replay, const ReceiverViewLookup* receiverViews, size_t currentUnit,
               bool cancellation, BorrowResults::Edges* resultCalls)
{
    if (!TryCheckBody(source, function, program, policy, runCounter, replay, receiverViews, currentUnit, cancellation,
                      resultCalls))
    {
        SetThreadBail(ThreadBailKind::Stop);
    }
}

} // namespace Agni::BorrowInternal
