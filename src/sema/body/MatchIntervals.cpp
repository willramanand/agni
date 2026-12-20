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

namespace Agni {

void MatchIntervals::Add(Source& s, const MatchValuePattern& pattern, Wide low,
                         Wide high, size_t arm_index, bool guarded) {
  if (pattern.m_Exclusive) {
    // L8 (D-C220): `a..b` stops before `b`; fold to the inclusive last value.
    if (high <= low) {
      RecordThreadStop(s, "E0312",
                       "empty range pattern: " + WideDecimal(low) + ".." +
                           WideDecimal(high) + " matches no value",
                       pattern.m_Span);
      return;
    }
    high -= 1;  // == pattern.last(); the AST bound stays as written
  } else if (high < low) {
    RecordThreadStop(s, "E0312",
                     "empty range pattern: " + WideDecimal(low) +
                         " is above " + WideDecimal(high),
                     pattern.m_Span);
    return;
  }
  if (!guarded) {  // D649: a guarded arm neither covers nor overlaps
    intervals_.push_back({low, high, pattern.m_Span, arm_index});
  }
}

void MatchIntervals::Check(const Program& program, Source& s, const Type& type,
                           bool wildcard, Span span) {
  std::sort(intervals_.begin(), intervals_.end(),
            [](const Interval& a, const Interval& b) { return a.low < b.low; });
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
  auto relate = [&](const Interval& at, std::string message) {
    if (std::find(listed.begin(), listed.end(), at.span.m_Start) ==
        listed.end()) {
      listed.push_back(at.span.m_Start);
      overlap->m_Related.push_back({s.Locate(at.span), std::move(message)});
    }
  };
  for (size_t i = 1, reach = 0; i < intervals_.size(); ++i) {
    const auto& previous = intervals_[reach];
    const auto& next = intervals_[i];
    if (next.low <= previous.high) {
      const bool next_later = next.span.m_Start > previous.span.m_Start;
      const auto& later = next_later ? next : previous;
      const auto& earlier = next_later ? previous : next;
      const auto value = WideDecimal(next.low);
      if (!overlap) {
        primary = later.arm;
        overlap = Diagnostic{
            "E0311",
            "match pattern overlaps an earlier pattern (value " + value + ")",
            later.span, s.Locate(later.span)};
      }
      if (later.arm == primary) {
        relate(earlier, "earlier pattern (value " + value + ")");
      } else {
        relate(later, "also overlaps (value " + value + ")");
      }
    }
    if (next.high > previous.high) {
      reach = i;
    }
  }
  if (overlap) {
    RecordThreadStop(s, std::move(*overlap));
    return;
  }
  if (!wildcard) {
    // Domain gaps: char excludes the surrogates 0xD800..=0xDFFF.
    const bool character = type.Character();
    const Wide first = character ? Wide{0} : Minimum(type);
    const Wide last = character ? Wide{0x10FFFF} : Maximum(type);
    Wide cursor = first;
    auto skip_hole = [&] {
      if (character && cursor >= 0xD800 && cursor <= 0xDFFF) {
        cursor = 0xE000;
      }
    };
    skip_hole();
    for (const auto& interval : intervals_) {
      if (cursor > last || interval.low > cursor) {
        break;
      }
      if (interval.high >= cursor) {
        cursor = interval.high + 1;
        skip_hole();
      }
    }
    if (cursor <= last) {
      RecordThreadStop(
          s, "E0310",
          "a " + DisplayDiagnosticType(program, type) +
              " match must cover every value or include a `_` catch-all (first "
              "uncovered value " +
              WideDecimal(cursor) + ")",
          span);
      return;
    }
  }
}

}  // namespace Agni
