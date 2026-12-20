#pragma once

#include <cstddef>
#include <cstdint>
#include <set>
#include <string>
#include <type_traits>
#include <utility>

#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "source/Span.hpp"

namespace Agni
{

struct Program;
struct Source;
struct Type;

using SemaBailKind = ThreadBailKind;

inline auto RecordStop(Source& source, Diagnostic&& diagnostic) -> SemaBailKind
{
    RecordThreadStop(source, std::move(diagnostic));
    return SemaBailKind::Stop;
}

inline auto FailNonThrowing(Source& source, std::string code, std::string message, Span span) -> SemaBailKind
{
    RecordThreadStop(source, std::move(code), std::move(message), span);
    return SemaBailKind::Stop;
}

struct RecoverOutcome
{
    bool m_Ok = false;
    SemaBailKind m_Bail = SemaBailKind::None;
};

template <typename Body>
auto RecoverNonThrowing(Source& source, Body&& body) -> RecoverOutcome
{
    if (PollCancellationNonThrowing())
    {
        RecordThreadCancelled();
        return {false, SemaBailKind::Cancelled};
    }
    const auto k_Before = LastFailure().m_Count;
    const ThreadBailKind k_Saved = CurrentThreadBail();
    ClearThreadBail();
    SemaBailKind bail = SemaBailKind::None;
    if constexpr (std::is_same_v<std::invoke_result_t<Body&>, SemaBailKind>)
    {
        bail = body();
    }
    else
    {
        body();
    }
    if (bail == SemaBailKind::None)
    {
        bail = CurrentThreadBail();
    }
    if (bail == SemaBailKind::None)
    {
        SetThreadBail(k_Saved);
        return {true, SemaBailKind::None};
    }
    if (bail == SemaBailKind::Poisoned)
    {
        ClearThreadBail();
        return {false, SemaBailKind::None};
    }
    if (bail == SemaBailKind::Stop)
    {
        const auto k_Mark = LastFailure();
        if (k_Mark.m_Count == k_Before || k_Mark.m_Source != &source || source.m_Diagnostics.empty() ||
            source.m_Diagnostics.back().m_Code == "E0002")
        {
            SetThreadBail(SemaBailKind::Stop);
            return {false, SemaBailKind::Stop};
        }
        if (const size_t k_Limit = ErrorLimit(); k_Limit != 0 && source.m_Diagnostics.size() >= k_Limit)
        {
            FailNonThrowing(source, "E0002", ErrorLimitNote(k_Limit), source.m_Diagnostics.back().m_Span);
            return {false, SemaBailKind::Stop};
        }
        ClearThreadBail();
        return {false, SemaBailKind::None};
    }
    SetThreadBail(bail);
    return {false, bail};
}

auto IsPoisonedNominal(const Program& program, const Type& type) -> bool;

// One per invocation. Failed declarations stay in their original tables, but
// dependent declarations must not attempt to resolve their types again.
class DeclarationRecovery
{
public:
    [[nodiscard]]
    auto Stopped() const noexcept -> bool
    {
        return m_Stopped != SemaBailKind::None;
    }
    [[nodiscard]]
    auto StoppedBail() const noexcept -> SemaBailKind
    {
        return m_Stopped;
    }
    void Stop(SemaBailKind bail) noexcept
    {
        if (m_Stopped == SemaBailKind::None)
        {
            m_Stopped = bail;
        }
    }
    void ClearStopped() noexcept
    {
        m_Stopped = SemaBailKind::None;
    }

    // One declaration under recovery (D201): skipped when poisoned, poisoned when
    // it fails.
    template <typename Declaration, typename Body>
    void Check(Source& source, Declaration& declaration, Body&& body)
    {
        if (Stopped() || declaration.m_Poisoned)
        {
            return;
        }
        const auto k_Outcome = RecoverNonThrowing(source, body);
        if (k_Outcome.m_Bail != SemaBailKind::None)
        {
            m_Stopped = k_Outcome.m_Bail;
            return;
        }
        if (!k_Outcome.m_Ok)
        {
            declaration.m_Poisoned = true;
            ++m_Poisonings;
        }
    }
    // The declare pass: a parser placeholder (D227) registers like any
    // declaration and stays poisoned, so uses abort silently. One that fails to
    // register (a duplicate) is an ordinary poisoned duplicate from then on.
    template <typename Declaration, typename Body>
    void Enter(Source& source, Declaration& declaration, Body&& body)
    {
        if (Stopped())
        {
            return;
        }
        if (!declaration.m_Placeholder)
        {
            Check(source, declaration, body);
            return;
        }
        const auto k_Outcome = RecoverNonThrowing(source, body);
        if (k_Outcome.m_Bail != SemaBailKind::None)
        {
            m_Stopped = k_Outcome.m_Bail;
            return;
        }
        if (k_Outcome.m_Ok)
        {
            ++m_Poisonings;
        }
        else
        {
            declaration.m_Placeholder = false;
        }
    }

    // A declaration whose resolved signature names a poisoned nominal type is
    // poisoned too, so later phases and bodies never see a type that failed
    // (declaration order may have resolved it before it failed). Runs only after
    // new poisonings.

    void Propagate(Program& program);
    // Every nominal still being measured holds the failed one by value, so the
    // whole chain fails with it: a later declaration on the chain stays silent
    // instead of reporting the same cycle again (D224).

    void PoisonActive(Program& program, const std::set<std::string>& active);

private:
    size_t m_Poisonings = 0;
    size_t m_Propagated = 0;
    SemaBailKind m_Stopped = SemaBailKind::None;
};

} // namespace Agni
