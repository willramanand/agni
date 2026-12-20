#include "sema/body/MatchIntervals.hpp"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Ast.hpp"
#include "model/Display.hpp"
#include "model/Type.hpp"
#include "model/WideConstant.hpp"
#include "model/WideDecimal.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni
{

void MatchIntervals::Add(Source& s, const MatchValuePattern& pattern, Wide low, Wide high, size_t armIndex,
                         bool guarded)
{
    if (pattern.m_Exclusive)
    {
        // L8 (D-C220): `a..b` stops before `b`; fold to the inclusive last value.
        if (high <= low)
        {
            RecordThreadStop(
                s, "E0312", "empty range pattern: " + WideDecimal(low) + ".." + WideDecimal(high) + " matches no value",
                pattern.m_Span);
            return;
        }
        high -= 1; // == pattern.last(); the AST bound stays as written
    }
    else if (high < low)
    {
        RecordThreadStop(s, "E0312", "empty range pattern: " + WideDecimal(low) + " is above " + WideDecimal(high),
                         pattern.m_Span);
        return;
    }
    if (!guarded)
    { // D649: a guarded arm neither covers nor overlaps
        m_Intervals.push_back({low, high, pattern.m_Span, armIndex});
    }
}

void MatchIntervals::Check(const Program& program, Source& s, const Type& type, bool wildcard, Span span)
{
    std::sort(m_Intervals.begin(), m_Intervals.end(),
              [](const Interval& a, const Interval& b)
              {
                  return a.m_Low < b.m_Low;
              });
    // Sweep with the interval reaching furthest so far, so a wide pattern clashes
    // with every later-sorted pattern it covers, not only its sort neighbour.
    // Each clash pairs the arm later in source order with the earlier one it
    // overlaps. The first clash's later arm is the diagnostic; every earlier arm
    // it overlaps is related, and every other later arm is a related "also
    // overlaps" location. Related locations are keyed by arm (an or-pattern has
    // one interval per alternative), and each pattern is listed once.
    std::optional<Diagnostic> overlap;
    size_t primary = 0;
    std::vector<size_t> listed;
    const auto k_Relate = [&](const Interval& at, std::string message)
    {
        if (std::find(listed.begin(), listed.end(), at.m_Span.m_Start) == listed.end())
        {
            listed.push_back(at.m_Span.m_Start);
            overlap->m_Related.emplace_back(s.Locate(at.m_Span), std::move(message));
        }
    };
    for (size_t i = 1, reach = 0; i < m_Intervals.size(); ++i)
    {
        const auto& previous = m_Intervals[reach];
        const auto& next = m_Intervals[i];
        if (next.m_Low <= previous.m_High)
        {
            const bool k_NextLater = next.m_Span.m_Start > previous.m_Span.m_Start;
            const auto& later = k_NextLater ? next : previous;
            const auto& earlier = k_NextLater ? previous : next;
            const auto k_Value = WideDecimal(next.m_Low);
            if (!overlap)
            {
                primary = later.m_Arm;
                overlap = Diagnostic{"E0311", "match pattern overlaps an earlier pattern (value " + k_Value + ")",
                                     later.m_Span, s.Locate(later.m_Span)};
            }
            if (later.m_Arm == primary)
            {
                k_Relate(earlier, "earlier pattern (value " + k_Value + ")");
            }
            else
            {
                k_Relate(later, "also overlaps (value " + k_Value + ")");
            }
        }
        if (next.m_High > previous.m_High)
        {
            reach = i;
        }
    }
    if (overlap)
    {
        RecordThreadStop(s, std::move(*overlap));
        return;
    }
    if (!wildcard)
    {
        // Domain gaps: char excludes the surrogates 0xD800..=0xDFFF.
        const bool k_Character = type.Character();
        const Wide k_First = k_Character ? Wide{0} : Minimum(type);
        const Wide k_Last = k_Character ? Wide{0x10FFFF} : Maximum(type);
        Wide cursor = k_First;
        const auto k_SkipHole = [&]
        {
            if (k_Character && cursor >= 0xD800 && cursor <= 0xDFFF)
            {
                cursor = 0xE000;
            }
        };
        k_SkipHole();
        for (const auto& interval : m_Intervals)
        {
            if (cursor > k_Last || interval.m_Low > cursor)
            {
                break;
            }
            if (interval.m_High >= cursor)
            {
                cursor = interval.m_High + 1;
                k_SkipHole();
            }
        }
        if (cursor <= k_Last)
        {
            RecordThreadStop(s, "E0310",
                             "a " + DisplayDiagnosticType(program, type) +
                                 " match must cover every value or include a `_` catch-all (first "
                                 "uncovered value " +
                                 WideDecimal(cursor) + ")",
                             span);
            return;
        }
    }
}

} // namespace Agni
